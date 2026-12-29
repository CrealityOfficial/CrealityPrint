#include "MainFrame.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "ParameterSwitchTrace.hpp"

#include <wx/colour.h>
#include <wx/panel.h>
#include <wx/window.h>
#include <wx/wupdlock.h>
#ifdef __WXMSW__
#include <wx/dcclient.h>
#include <wx/dcmemory.h>
#endif
#include <wx/notebook.h>
#include <wx/listbook.h>
#include <wx/simplebook.h>
#include <wx/icon.h>
#include <wx/sizer.h>
#include <wx/menu.h>
#include <wx/progdlg.h>
#include <wx/tooltip.h>
//#include <wx/glcanvas.h>
#include <wx/filename.h>
#include <wx/debug.h>
#include <wx/utils.h> 

#include <boost/algorithm/string/predicate.hpp>
#include <boost/log/trivial.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/filesystem/path.hpp>

#include "GUI.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/DoubleWallValidation.hpp"
#include "libslic3r/SLAPrint.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Time.hpp"
#include "libslic3r/Utils.hpp"

 #include "Project.hpp"
 #include "CalibrationPanel.hpp"
 #include "UnsavedChangesDialog.hpp"
 #include "Widgets/SideButton.hpp"
 #include "Widgets/SideMenuPopup.hpp"

#include "Tab.hpp"
#include "ProgressStatusBar.hpp"
#include "3DScene.hpp"
#include "ParamsDialog.hpp"
#include "PrintHostDialogs.hpp"
#include "wxExtensions.hpp"
#include "GUI_ObjectList.hpp"
#include "Mouse3DController.hpp"
#include "ParamsPanel.hpp"
#include "Monitor.hpp"
//#include "RemovableDriveManager.hpp"
#include "InstanceCheck.hpp"
#include "I18N.hpp"
#include "GLCanvas3D.hpp"
#include "Plater.hpp"
#include "SidebarLayout.hpp"
#include "WebViewDialog.hpp"
#include "../Utils/Process.hpp"
#include "format.hpp"
// BBS
#include "PartPlate.hpp"
#include "Preferences.hpp"
#include "Widgets/ProgressDialog.hpp"
#include "BindDialog.hpp"
#include "../Utils/MacDarkMode.hpp"

#include <fstream>
#include <string_view>

#include <boost/uuid/detail/md5.hpp>
#include <boost/algorithm/hex.hpp>
#include <boost/filesystem.hpp>

#include "GUI_App.hpp"
#include "MsgDialog.hpp"
#include "Notebook.hpp"
#include "GUI_Factories.hpp"
#include "GUI_ObjectList.hpp"
#include "NotificationManager.hpp"
#include "MarkdownTip.hpp"
#include "NetworkTestDialog.hpp"
#include "ConfigWizard.hpp"
#include "Widgets/WebView.hpp"
#include "DailyTips.hpp"
#include "LoadOldPresets.hpp"
#include "ReleaseNote.hpp"
#include "LoadOldPresetsFromFolder.hpp"
#include "slic3r/GUI/print_manage/Utils.hpp"
#ifdef _WIN32
#include <wx/glcanvas.h>
#include <dbt.h>
#include <dwmapi.h>
#include <shlobj.h>
#endif // _WIN32
#include <cmath>
#ifdef __WXGTK3__
#include <gtk/gtk.h>
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/gdkwayland.h>
#endif
#endif
#include <slic3r/GUI/CreatePresetsDialog.hpp>
#include "slic3r/GUI/WebModelLibraryView.hpp"
#include "print_manage/AppMgr.hpp"
#define ALL_PLATFORM 1
#include "UpdateParams.hpp"
#include "libslic3r/common_header/common_header.h"
#include "CommunicateWithCXCloud.hpp"
#include "slic3r/Utils/TestHelper.hpp"
#include "slic3r/GUI/AnalyticsDataUploadManager.hpp"
#include "slic3r/GUI/print_manage/data/DataCenter.hpp"
#include "slic3r/GUI/simple/MCPChatPanel.hpp"
#include "slic3r/GUI/simple/bridge/SlicerBridge.hpp"

namespace Slic3r {
namespace GUI {

#if defined(__WXGTK3__) && defined(GDK_WINDOWING_WAYLAND)
// On Wayland the main window has no system title bar (the top bar draws its own buttons), so it came out
// with square corners, unlike every other GNOME window. Its corners are cut to libadwaita's window radius
// whenever GNOME would round them: not maximized, tiled or fullscreen.
static constexpr double GNOME_WINDOW_RADIUS = 12.; // libadwaita's $window_radius, logical pixels

static GtkWidget* gtk_toplevel_of(wxWindow* window)
{
    wxWindow* top = window != nullptr ? wxGetTopLevelParent(window) : nullptr;
    if (top == nullptr || top->GetHandle() == nullptr)
        return nullptr;
    GtkWidget* widget = gtk_widget_get_toplevel(GTK_WIDGET(top->GetHandle()));
    return GTK_IS_WINDOW(widget) ? widget : nullptr;
}

static bool gtk_toplevel_rounds_corners(GtkWidget* toplevel)
{
    if (toplevel == nullptr || !GDK_IS_WAYLAND_DISPLAY(gtk_widget_get_display(toplevel)) ||
        gtk_window_get_decorated(GTK_WINDOW(toplevel)))
        return false;
    GdkWindow* gdk_window = gtk_widget_get_window(toplevel);
    if (gdk_window == nullptr)
        return false;
    const GdkWindowState square = GdkWindowState(GDK_WINDOW_STATE_MAXIMIZED | GDK_WINDOW_STATE_FULLSCREEN |
                                                 GDK_WINDOW_STATE_TILED | GDK_WINDOW_STATE_TOP_TILED |
                                                 GDK_WINDOW_STATE_RIGHT_TILED | GDK_WINDOW_STATE_BOTTOM_TILED |
                                                 GDK_WINDOW_STATE_LEFT_TILED);
    return (gdk_window_get_state(gdk_window) & square) == 0;
}

// Runs after the window and every GTK-drawn child have painted: keeps only the pixels inside the rounded
// rectangle (DEST_IN is unbounded, so the fill clears everything outside the path, antialiased).
static gboolean on_toplevel_draw_round_corners(GtkWidget* widget, cairo_t* cr, gpointer)
{
    if (!gtk_toplevel_rounds_corners(widget))
        return FALSE;
    const double w = gtk_widget_get_allocated_width(widget);
    const double h = gtk_widget_get_allocated_height(widget);
    const double r = GNOME_WINDOW_RADIUS;
    cairo_save(cr);
    cairo_new_path(cr);
    cairo_arc(cr, w - r, r, r, -M_PI / 2, 0);
    cairo_arc(cr, w - r, h - r, r, 0, M_PI / 2);
    cairo_arc(cr, r, h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, r, r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_DEST_IN);
    cairo_set_source_rgba(cr, 0, 0, 0, 1);
    cairo_fill(cr);
    cairo_restore(cr);
    return FALSE;
}

static gboolean on_toplevel_state_changed(GtkWidget* widget, GdkEventWindowState*, gpointer)
{
    gtk_widget_queue_draw(widget); // corners come and go with maximize/tile/fullscreen
    return FALSE;
}

static void enable_gnome_rounded_corners(wxWindow* frame)
{
    GtkWidget* toplevel = gtk_toplevel_of(frame);
    if (toplevel == nullptr || !GDK_IS_WAYLAND_DISPLAY(gtk_widget_get_display(toplevel)))
        return;
    // A transparent window background keeps GTK from declaring the whole surface opaque to the compositor,
    // which would show the cleared corners as black. The children still cover every pixel inside.
    GtkCssProvider* css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css, "window { background-color: transparent; }", -1, nullptr);
    gtk_style_context_add_provider(gtk_widget_get_style_context(toplevel), GTK_STYLE_PROVIDER(css),
                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
    g_signal_connect_after(toplevel, "draw", G_CALLBACK(on_toplevel_draw_round_corners), nullptr);
    g_signal_connect(toplevel, "window-state-event", G_CALLBACK(on_toplevel_state_changed), nullptr);
}

bool window_corner_radius(wxWindow* window, double& radius)
{
    if (!gtk_toplevel_rounds_corners(gtk_toplevel_of(window)))
        return false;
    radius = GNOME_WINDOW_RADIUS;
    return true;
}
#else
bool window_corner_radius(wxWindow*, double&) { return false; }
#endif

static void ensure_web_model_view_ready(WebModelLibraryView* model_view)
{
    if (!model_view)
        return;

    // Programmatic tab switches do not always emit the notebook selection event.
    if (!model_view->IsInitialized()) {
        model_view->open_default_page();
    }

    model_view->Show();
}

wxDEFINE_EVENT(EVT_SELECT_TAB, wxCommandEvent);
wxDEFINE_EVENT(EVT_HTTP_ERROR, wxCommandEvent);
wxDEFINE_EVENT(EVT_USER_LOGIN, wxCommandEvent);
wxDEFINE_EVENT(EVT_USER_LOGIN_HANDLE, wxCommandEvent);
wxDEFINE_EVENT(EVT_CHECK_PRIVACY_VER, wxCommandEvent);
wxDEFINE_EVENT(EVT_CHECK_PRIVACY_SHOW, wxCommandEvent);
wxDEFINE_EVENT(EVT_SHOW_IP_DIALOG, wxCommandEvent);
wxDEFINE_EVENT(EVT_SET_SELECTED_MACHINE, wxCommandEvent);
wxDEFINE_EVENT(EVT_UPDATE_MACHINE_LIST, wxCommandEvent);
wxDEFINE_EVENT(EVT_UPDATE_PRESET_CB, SimpleEvent);



// BBS: backup
wxDEFINE_EVENT(EVT_BACKUP_POST, wxCommandEvent);
wxDEFINE_EVENT(EVT_LOAD_URL, wxCommandEvent);
wxDEFINE_EVENT(EVT_LOAD_PRINTER_URL, LoadPrinterViewEvent);

enum class ERescaleTarget
{
    Mainframe,
    SettingsDialog
};

#ifdef __APPLE__
class CrealityPrintTaskBarIcon : public wxTaskBarIcon
{
public:
    CrealityPrintTaskBarIcon(wxTaskBarIconType iconType = wxTBI_DEFAULT_TYPE) : wxTaskBarIcon(iconType) {}
    wxMenu *CreatePopupMenu() override {
        wxMenu *menu = new wxMenu;
        if (wxGetApp().app_config->get("single_instance") == "false") {
            // Only allow opening a new PrusaSlicer instance on OSX if "single_instance" is disabled,
            // as starting new instances would interfere with the locking mechanism of "single_instance" support.
            append_menu_item(menu, wxID_ANY, _L("New Window"), _L("Open a new window"),
            [](wxCommandEvent&) { start_new_slicer(); }, "", nullptr);
        }
//        append_menu_item(menu, wxID_ANY, _L("G-code Viewer") + dots, _L("Open G-code Viewer"),
//            [](wxCommandEvent&) { start_new_gcodeviewer_open_file(); }, "", nullptr);
        return menu;
    }
};
/*class GCodeViewerTaskBarIcon : public wxTaskBarIcon
{
public:
    GCodeViewerTaskBarIcon(wxTaskBarIconType iconType = wxTBI_DEFAULT_TYPE) : wxTaskBarIcon(iconType) {}
    wxMenu *CreatePopupMenu() override {
        wxMenu *menu = new wxMenu;
        append_menu_item(menu, wxID_ANY, _L("Open PrusaSlicer"), _L("Open a new PrusaSlicer"),
            [](wxCommandEvent&) { start_new_slicer(nullptr, true); }, "", nullptr);
        //append_menu_item(menu, wxID_ANY, _L("G-code Viewer") + dots, _L("Open new G-code Viewer"),
        //    [](wxCommandEvent&) { start_new_gcodeviewer_open_file(); }, "", nullptr);
        return menu;
    }
};*/
#endif // __APPLE__

// Load the icon either from the exe, or from the ico file.
static wxIcon main_frame_icon(GUI_App::EAppMode app_mode)
{
#if _WIN32
    std::wstring path(size_t(MAX_PATH), wchar_t(0));
    int len = int(::GetModuleFileName(nullptr, path.data(), MAX_PATH));
    if (len > 0 && len < MAX_PATH) {
        path.erase(path.begin() + len, path.end());
        //BBS: remove GCodeViewer as seperate APP logic
        /*if (app_mode == GUI_App::EAppMode::GCodeViewer) {
            // Only in case the slicer was started with --gcodeviewer parameter try to load the icon from prusa-gcodeviewer.exe
            // Otherwise load it from the exe.
            for (const std::wstring_view exe_name : { std::wstring_view(L"prusa-slicer.exe"), std::wstring_view(L"prusa-slicer-console.exe") })
                if (boost::iends_with(path, exe_name)) {
                    path.erase(path.end() - exe_name.size(), path.end());
                    path += L"prusa-gcodeviewer.exe";
                    break;
                }
        }*/
    }
    //return wxIcon(path, wxBITMAP_TYPE_ICO);
    //--lsg filedialog icon
    return wxIcon(Slic3r::var(Slic3r::CxBuildInfo::getIconName_noTheme() + "_128px.png"), wxBITMAP_TYPE_PNG);
#else
    return wxIcon();
#endif // _WIN32
}

// BBS
#ifdef __WXMSW__
// wxWidgets 3.3 adds WS_CAPTION whenever native window-button styles are
// requested. Add those native styles after creating the HWND instead.
#define BORDERLESS_FRAME_STYLE wxRESIZE_BORDER
#elif !defined(__APPLE__)
#define BORDERLESS_FRAME_STYLE (wxRESIZE_BORDER | wxMINIMIZE_BOX | wxMAXIMIZE_BOX | wxCLOSE_BOX)
#else
#define BORDERLESS_FRAME_STYLE (wxMINIMIZE_BOX | wxMAXIMIZE_BOX | wxCLOSE_BOX)
#endif

wxDEFINE_EVENT(EVT_SYNC_CLOUD_PRESET,     SimpleEvent);

#ifdef __APPLE__
static const wxString ctrl = ("Ctrl+");
#else
static const wxString ctrl = _L("Ctrl+");
#endif

MainFrame::MainFrame()
    : DPIFrame(NULL, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, BORDERLESS_FRAME_STYLE, "mainframe")
    , m_printhost_queue_dlg(new PrintHostQueueDialog(this))
    // BBS
    , m_recent_projects(30)
    , m_settings_dialog(this)
{
#ifdef __WXOSX__
    set_miniaturizable(GetHandle());
#endif
#ifdef __WXMSW__
    // The HWND was deliberately created without wx window-button styles, so it
    // never had WS_CAPTION. Convert wxWidgets' captionless WS_POPUP window into
    // an overlapped resizable window and add the native capabilities required by
    // the custom titlebar.
    HWND hWnd = GetHandle();
    const LONG_PTR window_style = ::GetWindowLongPtr(hWnd, GWL_STYLE);
    const LONG_PTR custom_style = (window_style & ~(WS_CAPTION | WS_POPUP)) |
        WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
    if (custom_style != window_style) {
        ::SetWindowLongPtr(hWnd, GWL_STYLE, custom_style);
        ::SetWindowPos(hWnd, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    // The custom title bar, native sidebar and OpenGL canvas use different
    // surfaces. DWM can animate a mixture of their old and new bounds.
    const BOOL disable_transitions = TRUE;
    const HRESULT transition_result = ::DwmSetWindowAttribute(hWnd, DWMWA_TRANSITIONS_FORCEDISABLED,
        &disable_transitions, sizeof(disable_transitions));
    if (FAILED(transition_result))
        BOOST_LOG_TRIVIAL(warning) << "MainFrame: could not disable native window transitions, HRESULT=" << transition_result;
#endif
    wxGetApp().start_http_server();
    //if (!wxGetApp().app_config->has("user_mode")) { 
    //    wxGetApp().app_config->set("user_mode", "simple");
    //    wxGetApp().app_config->set_bool("developer_mode", false);
    //    wxGetApp().app_config->save();
    //}

    wxGetApp().app_config->set_bool("internal_developer_mode", false);

    wxString max_recent_count_str = wxGetApp().app_config->get("max_recent_count");
    long     max_recent_count     = 30;
    if (max_recent_count_str.ToLong(&max_recent_count))
        set_max_recent_count((int)max_recent_count);

    //reset log level
    auto loglevel = wxGetApp().app_config->get("log_severity_level");
    Slic3r::set_logging_level(Slic3r::level_string_to_boost(loglevel));

    // BBS
    m_recent_projects.SetMenuPathStyle(wxFH_PATH_SHOW_ALWAYS);
    MarkdownTip::Recreate(this);
    ProcessTip::Recreate(this);

    // Fonts were created by the DPIFrame constructor for the monitor, on which the window opened.
    wxGetApp().update_fonts(this);

//#ifndef __APPLE__
    m_topbar         = new BBLTopbar(this);
//#else
//     auto panel_topbar = new wxPanel(this, wxID_ANY);
//     panel_topbar->SetBackgroundColour(wxColour(38, 46, 48));
//     auto sizer_tobar = new wxBoxSizer(wxVERTICAL);
//     panel_topbar->SetSizer(sizer_tobar);
//     panel_topbar->Layout();
// #endif

    //wxAuiToolBar* toolbar = new wxAuiToolBar();
/*
#ifndef __WXOSX__ // Don't call SetFont under OSX to avoid name cutting in ObjectList
    this->SetFont(this->normal_font());
#endif
    // Font is already set in DPIFrame constructor
*/

#ifdef __APPLE__
	m_reset_title_text_colour_timer = new wxTimer();
	m_reset_title_text_colour_timer->SetOwner(this);
	Bind(wxEVT_TIMER, [this](auto& e) {
		set_title_colour_after_set_title(GetHandle());
		m_reset_title_text_colour_timer->Stop();
	});
	this->Bind(wxEVT_FULLSCREEN, [this](wxFullScreenEvent& e) {
		set_tag_when_enter_full_screen(e.IsFullScreen());
		if (!e.IsFullScreen()) {
            if (m_reset_title_text_colour_timer) {
                m_reset_title_text_colour_timer->Stop();
                m_reset_title_text_colour_timer->Start(500);
            }
		}
		e.Skip();
	});
#endif

#ifdef __APPLE__
    // Initialize the docker task bar icon.
    switch (wxGetApp().get_app_mode()) {
    default:
    case GUI_App::EAppMode::Editor:
        m_taskbar_icon = std::make_unique<CrealityPrintTaskBarIcon>(wxTBI_DOCK);
        m_taskbar_icon->SetIcon(wxIcon(Slic3r::var("CrealityPrint-mac_256px.ico"), wxBITMAP_TYPE_ICO), "CrealityPrint");
        break;
    case GUI_App::EAppMode::GCodeViewer:
        break;
    }
#endif // __APPLE__

    // Load the icon either from the exe, or from the ico file.
    SetIcon(main_frame_icon(wxGetApp().get_app_mode()));

    // initialize tabpanel and menubar
    init_tabpanel();
    if (wxGetApp().is_gcode_viewer())
        init_menubar_as_gcodeviewer();
    else
        init_menubar_as_editor();

    // BBS
#if 0
    // This is needed on Windows to fake the CTRL+# of the window menu when using the numpad
    wxAcceleratorEntry entries[6];
    entries[0].Set(wxACCEL_CTRL, WXK_NUMPAD1, wxID_HIGHEST + 1);
    entries[1].Set(wxACCEL_CTRL, WXK_NUMPAD2, wxID_HIGHEST + 2);
    entries[2].Set(wxACCEL_CTRL, WXK_NUMPAD3, wxID_HIGHEST + 3);
    entries[3].Set(wxACCEL_CTRL, WXK_NUMPAD4, wxID_HIGHEST + 4);
    entries[4].Set(wxACCEL_CTRL, WXK_NUMPAD5, wxID_HIGHEST + 5);
    entries[5].Set(wxACCEL_CTRL, WXK_NUMPAD6, wxID_HIGHEST + 6);
    wxAcceleratorTable accel(6, entries);
    SetAcceleratorTable(accel);
#endif // _WIN32

    // BBS
    //wxAcceleratorEntry entries[13];
    //int index = 0;
    //entries[index++].Set(wxACCEL_CTRL, (int)'N', wxID_HIGHEST + wxID_NEW);
    //entries[index++].Set(wxACCEL_CTRL, (int)'O', wxID_HIGHEST + wxID_OPEN);
    //entries[index++].Set(wxACCEL_CTRL, (int)'S', wxID_HIGHEST + wxID_SAVE);
    //entries[index++].Set(wxACCEL_CTRL | wxACCEL_SHIFT, (int)'S', wxID_HIGHEST + wxID_SAVEAS);
    //entries[index++].Set(wxACCEL_CTRL, (int)'X', wxID_HIGHEST + wxID_CUT);
    ////entries[index++].Set(wxACCEL_CTRL, (int)'I', wxID_HIGHEST + wxID_ADD);
    //entries[index++].Set(wxACCEL_CTRL, (int)'A', wxID_HIGHEST + wxID_SELECTALL);
    //entries[index++].Set(wxACCEL_NORMAL, (int)27 /* escape */, wxID_HIGHEST + wxID_CANCEL);
    //entries[index++].Set(wxACCEL_CTRL, (int)'Z', wxID_HIGHEST + wxID_UNDO);
    //entries[index++].Set(wxACCEL_CTRL, (int)'Y', wxID_HIGHEST + wxID_REDO);
    //entries[index++].Set(wxACCEL_CTRL, (int)'C', wxID_HIGHEST + wxID_COPY);
    //entries[index++].Set(wxACCEL_CTRL, (int)'V', wxID_HIGHEST + wxID_PASTE);
    //entries[index++].Set(wxACCEL_CTRL, (int)'P', wxID_HIGHEST + wxID_PREFERENCES);
    //entries[index++].Set(wxACCEL_CTRL, (int)'I', wxID_HIGHEST + wxID_FILE6);
    //wxAcceleratorTable accel(sizeof(entries) / sizeof(entries[0]), entries);
    //SetAcceleratorTable(accel);

    //Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_plater->new_project(); }, wxID_HIGHEST + wxID_NEW);
    //Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_plater->load_project(); }, wxID_HIGHEST + wxID_OPEN);
    //// BBS: close save project
    //Bind(wxEVT_MENU, [this](wxCommandEvent&) { if (m_plater) m_plater->save_project(); }, wxID_HIGHEST + wxID_SAVE);
    //Bind(wxEVT_MENU, [this](wxCommandEvent&) { if (m_plater) m_plater->save_project(true); }, wxID_HIGHEST + wxID_SAVEAS);
    ////Bind(wxEVT_MENU, [this](wxCommandEvent&) { if (m_plater) m_plater->add_model(); }, wxID_HIGHEST + wxID_ADD);
    ////Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_plater->remove_selected(); }, wxID_HIGHEST + wxID_DELETE);
    //Bind(wxEVT_MENU, [this](wxCommandEvent&) {
    //        if (!can_add_models())
    //            return;
    //        if (m_plater) {
    //            m_plater->add_model();
    //        }
    //    }, wxID_HIGHEST + wxID_FILE6);
    //Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_plater->select_all(); }, wxID_HIGHEST + wxID_SELECTALL);
    //Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_plater->deselect_all(); }, wxID_HIGHEST + wxID_CANCEL);
    //Bind(wxEVT_MENU, [this](wxCommandEvent&) {
    //    if (m_plater->is_view3D_shown())
    //        m_plater->undo();
    //    }, wxID_HIGHEST + wxID_UNDO);
    //Bind(wxEVT_MENU, [this](wxCommandEvent&) {
    //    if (m_plater->is_view3D_shown())
    //        m_plater->redo();
    //    }, wxID_HIGHEST + wxID_REDO);
    //Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_plater->copy_selection_to_clipboard(); }, wxID_HIGHEST + wxID_COPY);
    //Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_plater->paste_from_clipboard(); }, wxID_HIGHEST + wxID_PASTE);
    //Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_plater->cut_selection_to_clipboard(); }, wxID_HIGHEST + wxID_CUT);
    Bind(wxEVT_SIZE, [this, last_maximized = -1](wxSizeEvent&) mutable {
            const bool maximized = this->IsMaximized();
            BOOST_LOG_TRIVIAL(trace) << "mainframe: size changed, is maximized = " << maximized;
#ifndef __APPLE__
            if (last_maximized != int(maximized)) {
                last_maximized = int(maximized);
                if (maximized) {
                    m_topbar->SetWindowSize();
                } else {
                    m_topbar->SetMaximizedSize();
                }
            }
#endif
#ifdef __WXMSW__
        // Resized children repaint themselves; avoid invalidating the entire child tree
        // (which forces a second synchronous 3D OpenGL render on every resize tick).
        Layout();
#else
        Refresh();
        Layout();
#endif
        });

    //BBS
    Bind(EVT_SELECT_TAB, [this](wxCommandEvent&evt) {
        TabPosition pos = (TabPosition)evt.GetInt();
        select_tab(static_cast<size_t>(pos));
    });

    Bind(EVT_SYNC_CLOUD_PRESET, &MainFrame::on_select_default_preset, this);

    static bool first_frame = false;
    Bind(wxEVT_PAINT, [this](wxEvent& event) {
        if (first_frame == false) {
            first_frame = true;
            if (wxGetApp().is_enable_test()) {
                this->Maximize();
            }
            ADD_TEST_RESPONE("APP", "READY", 0, "");
        }
    });

//    Bind(wxEVT_MENU,
//        [this](wxCommandEvent&)
//        {
//            PreferencesDialog dlg(this);
//            dlg.ShowModal();
//#if ENABLE_GCODE_LINES_ID_IN_H_SLIDER
//            if (dlg.seq_top_layer_only_changed() || dlg.seq_seq_top_gcode_indices_changed())
//#else
//            if (dlg.seq_top_layer_only_changed())
//#endif // ENABLE_GCODE_LINES_ID_IN_H_SLIDER
//                plater()->refresh_print();
//        }, wxID_HIGHEST + wxID_PREFERENCES);


    // set default tooltip timer in msec
    // SetAutoPop supposedly accepts long integers but some bug doesn't allow for larger values
    // (SetAutoPop is not available on GTK.)
    wxToolTip::SetAutoPop(32767);

    m_loaded = true;

    // initialize layout
    m_main_sizer = new wxBoxSizer(wxVERTICAL);
    wxSizer* sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(m_topbar, 0, wxEXPAND);
    sizer->Add(m_main_sizer, 1, wxEXPAND);
    SetSizerAndFit(sizer);
    // initialize layout from config
    update_layout();
    sizer->SetSizeHints(this);

    // BBS
    Fit();

    //const wxSize min_size = wxGetApp().get_min_size(); //wxSize(76*wxGetApp().em_unit(), 49*wxGetApp().em_unit());
    const wxSize min_size = GetMinimumWindowSize();

    //SetMinSize(min_size/*wxSize(760, 490)*/);
    //SetSize(wxSize(FromDIP(1293), FromDIP(727)));

#ifdef __APPLE__
// Using SetMinSize() on Mac messes up the window position in some cases
// cf. https://groups.google.com/forum/#!topic/wx-users/yUKPBBfXWO0
    SetSize(min_size/*wxSize(760, 490)*/);
#else
    SetMinSize(min_size);
    SetSize(min_size);

	//on some screen size(1920 * 1080), when minimize the frame, the closeBtn and Maximize button would be hidden if use GetMinSize()
    //SetSize(wxSize(FromDIP(1050), FromDIP(700)));
#endif

    Layout();

#if defined(__WXGTK3__) && defined(GDK_WINDOWING_WAYLAND)
    enable_gnome_rounded_corners(this);
#endif

     update_title();

    // declare events
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& event) {
        ParameterSwitchTrace trace("MainFrame.close", this);
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__<< ": mainframe received close_widow event";
        if (event.CanVeto() && m_plater->get_view3D_canvas3D()->get_gizmos_manager().is_in_editing_mode(true)) {
            // prevents to open the save dirty project dialog
            event.Veto();
            m_ai_history_close_ready = false;
            CancelAIChatHistoryClose();
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << "cancelled by gizmo in editing";
            return;
        }

        if (event.CanVeto() && !m_ai_history_close_ready) {
            event.Veto();
            if (m_ai_history_close_pending) return;
            m_ai_history_close_pending = true;
            wxWeakRef<MainFrame> window(this);
            FlushAIChatHistoryForClose([window](bool saved) {
                if (!window) return;
                window->m_ai_history_close_pending = false;
                if (!saved && show_dialog_message(
                        _L("AI chat history could not be saved. Finish any active AI operation and retry, or close without saving the latest messages?"),
                        _L("AI chat history"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING, window.get()) != wxYES)
                    return;
                window->m_ai_history_close_ready = true;
                window->CallAfter([window] { if (window) window->Close(); });
            });
            return;
        }

        //BBS:
        //if (event.CanVeto() && !wxGetApp().check_and_save_current_preset_changes(_L("Application is closing"), _L("Closing Application while some presets are modified."))) {
        //    event.Veto();
        //    return;
        //}
        auto check = [](bool yes_or_no) {
            if (yes_or_no)
                return true;
            return wxGetApp().check_and_save_current_preset_changes(_L("Application is closing"), _L("Closing Application while some presets are modified."));
        };

        // BBS: close save project
        int result;
        if (event.CanVeto() && ((result = m_plater->close_with_confirm(check)) == wxID_CANCEL)) {
            event.Veto();
            m_ai_history_close_ready = false;
            CancelAIChatHistoryClose();
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< "cancelled by close_with_confirm selection";
            return;
        }
        if (event.CanVeto() && !wxGetApp().check_print_host_queue()) {
            event.Veto();
            m_ai_history_close_ready = false;
            CancelAIChatHistoryClose();
            return;
        }

    #if 0 // BBS
        //if (m_plater != nullptr) {
        //    int saved_project = m_plater->save_project_if_dirty(_L("Closing Application. Current project is modified."));
        //    if (saved_project == wxID_CANCEL) {
        //        event.Veto();
        //        return;
        //    }
        //    // check unsaved changes only if project wasn't saved
        //    else if (plater()->is_project_dirty() && saved_project == wxID_NO && event.CanVeto() &&
        //             (plater()->is_presets_dirty() && !wxGetApp().check_and_save_current_preset_changes(_L("Application is closing"), _L("Closing Application while some presets are modified.")))) {
        //        event.Veto();
        //        return;
        //    }
        //}
    #endif

#if defined(__WIN32__) && wxUSE_WEBVIEW_EDGE
        // The close is now committed. Freeze new WebView work and capture PIDs
        // before any shutdown step can destroy a WebView control.
        WebView::BeginShutdown();
#endif
        MarkdownTip::ExitTip();

        m_plater->reset();
        this->shutdown();
        // propagate event

        wxGetApp().remove_mall_system_dialog();
#if defined(__WIN32__) && wxUSE_WEBVIEW_EDGE
        // Rescan survivors because WebView2 backends are initialized asynchronously.
        WebView::BeginShutdown();
#endif
        event.Skip();
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< ": mainframe finished process close_widow event";
    });

    //FIXME it seems this method is not called on application start-up, at least not on Windows. Why?
    // The same applies to wxEVT_CREATE, it is not being called on startup on Windows.
    Bind(wxEVT_ACTIVATE, [this](wxActivateEvent& event) {
        if (m_plater != nullptr && event.GetActive())
            m_plater->on_activate();
        event.Skip();
    });

// OSX specific issue:
// When we move application between Retina and non-Retina displays, The legend on a canvas doesn't redraw
// So, redraw explicitly canvas, when application is moved
//FIXME maybe this is useful for __WXGTK3__ as well?
    Bind(wxEVT_MOVE, [this](wxMoveEvent& event) {
        // A monitor move can change the available work area without changing DPI.
        bool monitor_changed = true;
#ifdef __WXMSW__
        if (HWND hwnd = GetHandle()) {
            void* monitor = static_cast<void*>(::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
            monitor_changed = monitor != m_last_monitor;
            m_last_monitor = monitor;
        }
#endif
        if (monitor_changed && !m_minimum_size_update_pending) {
            m_minimum_size_update_pending = true;
            CallAfter([this] {
                m_minimum_size_update_pending = false;
                UpdateMinimumWindowSize();
            });
        }
#ifdef __APPLE__
        wxGetApp().plater()->get_current_canvas3D()->set_as_dirty();
        wxGetApp().plater()->get_current_canvas3D()->request_extra_frame();
#endif
        event.Skip();
    });

    update_ui_from_settings();    // FIXME (?)

    if (m_plater != nullptr) {
        // BBS
        update_slice_print_status(eEventSliceUpdate, true, true);

        // BBS: backup project
        if (wxGetApp().app_config->get("backup_switch") == "true") {
            std::string backup_interval;
            if (!wxGetApp().app_config->get("app", "backup_interval", backup_interval))
                backup_interval = "10";
            Slic3r::set_backup_interval(boost::lexical_cast<long>(backup_interval));
        } else {
            Slic3r::set_backup_interval(0);
        }
        Slic3r::set_backup_callback([this](int action) {
            ParameterSwitchTrace trace("Backup.callback", this);
            trace.note("ACTION", " action=", action);
            if (action == 0) {
                wxPostEvent(this, wxCommandEvent(EVT_BACKUP_POST));
            }
            else if (action == 1) {
                if (!m_plater->gpu_paint_preparation_pending() && !m_plater->up_to_date(false, true)) {
                    trace.note("EXPORT_BEGIN");
                    const int result = m_plater->export_3mf(m_plater->model().get_backup_path() + "/.3mf", SaveStrategy::Backup);
                    trace.note("EXPORT_END", " result=", result);
                    if (result == 0)
                        m_plater->up_to_date(true, true);
                }
            }
         });
        Bind(EVT_BACKUP_POST, [](wxCommandEvent& e) {
            ParameterSwitchTrace trace("Backup.ui_tasks", nullptr);
            Slic3r::run_backup_ui_tasks();
            });
;    }
    this->Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &evt) {
#ifdef __APPLE__
        if (evt.CmdDown() && (evt.GetKeyCode() == 'H')) {
            //call parent_menu hide behavior
            return;}
        if (evt.CmdDown() && (!evt.ShiftDown()) && (evt.GetKeyCode() == 'M')) {
            this->Iconize();
            return;
        }
        if (evt.CmdDown() && evt.GetKeyCode() == 'Q') { wxPostEvent(this, wxCloseEvent(wxEVT_CLOSE_WINDOW)); return;}
        if (evt.CmdDown() && evt.RawControlDown() && evt.GetKeyCode() == 'F') {
            EnableFullScreenView(true);
            if (IsFullScreen()) {
                ShowFullScreen(false);
            } else {
                ShowFullScreen(true);
            }
            return;}
#endif
        if (evt.CmdDown() && evt.GetKeyCode() == 'R') {
            if (m_slice_enable)
                slice_plate(eSlicePlate);
            return;
        }
        if (evt.CmdDown() && evt.ShiftDown() && evt.GetKeyCode() == 'G') {
            if (!m_plater->apply_background_progress())
                return;
            m_print_enable = get_enable_print_status();
            m_print_btn->Enable(m_print_enable);
            if (m_print_enable) {
                const DM::Device& current_device = DM::DataCenter::Ins().get_current_device_data();
                if (current_device.deviceType == 1001) // fluidd 设备
                {
                    wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_FLUIDD_PRINT_MACHINE));
                }else
                {
                    wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_SEND_TO_LOCAL_NET_PRINTER));
                }
            }
            evt.Skip();
            return;
        }
        else if (evt.CmdDown() && evt.GetKeyCode() == 'G') { if (can_export_gcode()) { print_plate(eExportSlicedFile); } evt.Skip(); return; }
        if (evt.CmdDown() && evt.GetKeyCode() == 'J') { m_printhost_queue_dlg->Show(); return; }    
        if (evt.CmdDown() && evt.GetKeyCode() == 'N') { m_plater->new_project(); return;}
        if (evt.CmdDown() && evt.GetKeyCode() == 'O') { m_plater->load_project(); return;}
        if (evt.CmdDown() && evt.ShiftDown() && evt.GetKeyCode() == 'S') { if (can_save_as()) m_plater->save_project(true, FT_PROJECT); return;}
        else if (evt.CmdDown() && evt.GetKeyCode() == 'S') { if (can_save()) m_plater->save_project(false, FT_PROJECT); return;}
        if (evt.CmdDown() && evt.GetKeyCode() == 'F') { 
            if (m_plater && (m_tabpanel->GetSelection() == TabPosition::tp3DEditor || m_tabpanel->GetSelection() == TabPosition::tpPreview)) {
                m_plater->sidebar().can_search();
            }
        }
#ifdef __APPLE__
        if (evt.CmdDown() && evt.GetKeyCode() == ',')
#else
        if (evt.CmdDown() && evt.GetKeyCode() == 'P')
#endif
        {
            // Orca: Use GUI_App::open_preferences instead of direct call so windows associations are updated on exit
            wxGetApp().open_preferences();
            plater()->get_current_canvas3D()->force_set_focus();
            return;
        }

        if (evt.CmdDown() && evt.GetKeyCode() == 'I') {
            if (!can_add_models()) return;
            if (m_plater) { m_plater->add_file(); }
            return;
        }

#ifdef __APPLE__
        if (evt.GetKeyCode() == WXK_F5)
#else
        if (evt.GetKeyCode() == WXK_F3)
#endif
        {
            if (m_plater) {
                m_plater->center_selection();
            }
            return;
        }

        evt.Skip();
    });
    Bind(wxEVT_IDLE, ([this](wxIdleEvent &e) {
             repaint_sidebar_after_theme_change();
             if (m_topbar && m_plater) {
                 m_topbar->EnableSaveItem(can_save());
                 m_topbar->EnableUndoItem(m_plater->can_undo());
                 m_topbar->EnableRedoItem(m_plater->can_redo());
             }
             /*#ifdef __linux__
                
                m_plater->sidebar().Refresh();
                m_plater->sidebar().Update();
                
                if (this->m_param_panel) {
                    this->m_param_panel->Refresh();
                    this->m_param_panel->Update();
                }
            #endif*/
         }));
#ifdef _MSW_DARK_MODE
    // Apply the native frame theme before the first show, as on a theme change.
    wxGetApp().UpdateFrameDarkUI(this);
#endif // _MSW_DARK_MODE

    wxGetApp().persist_window_geometry(this, true);
    wxGetApp().persist_window_geometry(&m_settings_dialog, true);
    // bind events from DiffDlg
    diff_dialog = std::make_unique<DiffPresetDialog>(this);
    bind_diff_dialog();

    // 在程序启动时添加
  /*  boost::log::core::get()->set_logging_enabled(false);
    AllocConsole();
    freopen("CONOUT$", "w", stdout);
    freopen("CONOUT$", "w", stderr);*/
}

void MainFrame::bind_diff_dialog()
{
    auto get_tab = [](Preset::Type type) {
        Tab* null_tab = nullptr;
        for (Tab* tab : wxGetApp().tabs_list)
            if (tab->type() == type)
                return tab;
        return null_tab;
    };

    auto transfer = [this, get_tab](Preset::Type type) {
        get_tab(type)->transfer_options(diff_dialog->get_left_preset_name(type),
                                        diff_dialog->get_right_preset_name(type),
                                        diff_dialog->get_selected_options(type),
                                        &diff_dialog->get_source_printer_config(),
                                        &diff_dialog->get_target_printer_config());
    };

    auto process_options = [this](std::function<void(Preset::Type)> process) {
        const Preset::Type diff_dlg_type = diff_dialog->view_type();
        if (diff_dlg_type == Preset::TYPE_INVALID) {
            for (const Preset::Type& type : diff_dialog->types_list() )
                process(type);
        }
        else
            process(diff_dlg_type);
    };

    diff_dialog->Bind(EVT_DIFF_DIALOG_TRANSFER, [process_options, transfer](SimpleEvent&) { process_options(transfer); });
}


#ifdef __WXMSW__

static bool contains_live_wx_window(const wxWindow* root, const wxWindow* candidate, size_t& windows_checked)
{
    if (!root)
        return false;

    ++windows_checked;
    // The candidate may be a dangling value returned by wxWidgets' HWND map.
    // Only access it through the matching node reached from the live tree.
    if (root == candidate)
        return !root->IsBeingDeleted();

    for (wxWindow* child : root->GetChildren()) {
        if (contains_live_wx_window(child, candidate, windows_checked))
            return true;
    }

    return false;
}

static bool is_live_wx_window(const wxWindow* candidate, size_t& windows_checked)
{
    if (!candidate)
        return false;

    // Search every top-level tree so valid dialogs and auxiliary frames keep
    // their existing focus behaviour; only addresses absent from all live trees fail.
    for (wxWindow* top_level : wxTopLevelWindows) {
        if (contains_live_wx_window(top_level, candidate, windows_checked))
            return true;
    }

    return false;
}

static const char* get_last_focus_save_trigger(WXUINT message, WXWPARAM w_param)
{
    if (message == WM_ACTIVATE && LOWORD(w_param) == WA_INACTIVE)
        return "deactivate";

    if (message == WM_SYSCOMMAND && (w_param & 0xfff0) == SC_MINIMIZE)
        return "minimize";

    return nullptr;
}

static bool is_current_wx_focus_safe(wxWindow*& raw_focus_window, wxWindow*& focus_window, size_t& windows_checked)
{
    // Do not call FindFocus() here: it immediately dereferences the raw result
    // returned by DoFindFocus() to resolve composite controls. Validate the raw
    // address first, then resolve and validate the composite control separately.
    raw_focus_window = wxWindow::DoFindFocus();
    focus_window     = nullptr;
    if (!is_live_wx_window(raw_focus_window, windows_checked))
        return false;

    focus_window = raw_focus_window->GetMainWindowOfCompositeControl();
    if (!focus_window)
        return true; // IsDescendant(nullptr) is safe and preserves the existing behaviour.

    return focus_window == raw_focus_window || is_live_wx_window(focus_window, windows_checked);
}

static void redirect_invalid_focus_to_main_frame(HWND main_frame_hwnd, const char* trigger)
{
    const HWND focus_hwnd = ::GetFocus();
    if (!focus_hwnd || focus_hwnd == main_frame_hwnd)
        return;

    wxWindow* raw_focus_window = nullptr;
    wxWindow* focus_window     = nullptr;
    size_t    windows_checked  = 0;
    if (is_current_wx_focus_safe(raw_focus_window, focus_window, windows_checked))
        return;

    wchar_t class_name[256] = {0};
    ::GetClassNameW(focus_hwnd, class_name, 255);
    const HWND parent_hwnd            = ::GetParent(focus_hwnd);
    wchar_t    parent_class_name[256] = {0};
    if (parent_hwnd)
        ::GetClassNameW(parent_hwnd, parent_class_name, 255);

    BOOST_LOG_TRIVIAL(warning) << "[DoSaveLastFocus-Guard] REDIRECTING focus to MainFrame."
                               << " trigger=" << trigger << " focus_hwnd=" << static_cast<void*>(focus_hwnd)
                               << " raw_focus_window=" << static_cast<void*>(raw_focus_window)
                               << " focus_window=" << static_cast<void*>(focus_window) << " class=" << wxString(class_name).ToStdString()
                               << " parent_hwnd=" << static_cast<void*>(parent_hwnd)
                               << " parent_class=" << wxString(parent_class_name).ToStdString() << " windows_checked=" << windows_checked;

    ::SetFocus(main_frame_hwnd);

    const HWND redirected_focus_hwnd = ::GetFocus();
    if (!redirected_focus_hwnd || redirected_focus_hwnd == main_frame_hwnd)
        return;

    wxWindow* redirected_raw_focus_window = nullptr;
    wxWindow* redirected_focus_window     = nullptr;
    size_t    redirected_windows_checked  = 0;
    if (is_current_wx_focus_safe(redirected_raw_focus_window, redirected_focus_window, redirected_windows_checked))
        return;

    BOOST_LOG_TRIVIAL(error) << "[DoSaveLastFocus-Guard] MainFrame focus redirect failed; clearing unsafe focus."
                             << " trigger=" << trigger << " focus_hwnd=" << static_cast<void*>(redirected_focus_hwnd)
                             << " raw_focus_window=" << static_cast<void*>(redirected_raw_focus_window)
                             << " focus_window=" << static_cast<void*>(redirected_focus_window)
                             << " windows_checked=" << redirected_windows_checked;
    ::SetFocus(nullptr);
}

WXLRESULT MainFrame::MSWWindowProc(WXUINT nMsg, WXWPARAM wParam, WXLPARAM lParam)
{
    static bool restore_maximized_after_iconize = false;
    static RECT maximized_work_area_before_iconize{};
    static bool was_maximized = false;
    static bool was_minimized = false;
    static bool was_fullscreen = false;
    static wxBitmap expanding_dock;

    if (const char* trigger = get_last_focus_save_trigger(nMsg, wParam))
        redirect_invalid_focus_to_main_frame(GetHWND(), trigger);

    /* When we have a custom titlebar in the window, we don't need the non-client area of a normal window
     * to be painted. In order to achieve this, we handle the "WM_NCCALCSIZE" which is responsible for the
     * size of non-client area of a window and set the return value to 0. Also we have to tell the
     * application to not paint this area on activate and deactivation events so we also handle
     * "WM_NCACTIVATE" message. */
    switch (nMsg) {
    case WM_SYSCOMMAND: {
        if ((wParam & 0xfff0) == SC_MINIMIZE) {
            restore_maximized_after_iconize = false;

            HWND hWnd = GetHandle();
            if (::IsZoomed(hWnd)) {
                HMONITOR monitor = ::MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
                MONITORINFO monitor_info{sizeof(monitor_info)};
                if (monitor && ::GetMonitorInfo(monitor, &monitor_info)) {
                    const RECT& work_area = monitor_info.rcWork;
                    maximized_work_area_before_iconize = work_area;
                    restore_maximized_after_iconize = true;
                }
            }
        }
        break;
    }
    case WM_SIZE: {
        const bool minimized = wParam == SIZE_MINIMIZED;
        const bool restored_from_minimize = was_minimized && !minimized;
        was_minimized = minimized;

        const bool maximized = ::IsZoomed(GetHandle());
        const bool fullscreen = IsFullScreen();
        const bool mode_changed = !minimized && (maximized != was_maximized || fullscreen != was_fullscreen);
        if (!minimized) {
            was_maximized = maximized;
            was_fullscreen = fullscreen;
        }

        const bool workspace_transition = mode_changed || restored_from_minimize;
        wxBitmap previous_dock = std::exchange(expanding_dock, wxNullBitmap);
        const bool show_workspace = workspace_transition && m_plater && m_plater->IsShownOnScreen();
        // Compose only the native controls. WS_EX_COMPOSITED on the whole frame
        // would also buffer the OpenGL child, which has its own device context.
        auto sidebar_paint = show_workspace ? compose_sidebar_layout(m_plater->sidebar()) : ScopeGuard{};
        GLCanvas3D* canvas = show_workspace ? m_plater->get_current_canvas3D() : nullptr;
        if (canvas && !canvas->is_rendering_enabled())
            canvas = nullptr;
        // The canvas size handler renders synchronously, while sibling windows
        // can still be moving. Submit a frame once their layout is complete.
        if (canvas)
            canvas->enable_render(false);
        Slic3r::ScopeGuard resume_canvas([canvas] {
            if (canvas)
                canvas->enable_render(true);
        });

        const WXLRESULT result = wxFrame::MSWWindowProc(nMsg, wParam, lParam);

        // On mixed-resolution displays Windows may restore a maximized custom
        // frame with the smaller monitor's dimensions while IsZoomed() remains
        // true. Reapply the work area captured immediately before minimization.
        if (!minimized && restore_maximized_after_iconize && ::IsZoomed(GetHandle())) {
            restore_maximized_after_iconize = false;

            RECT saved_area = maximized_work_area_before_iconize;
            HMONITOR monitor = ::MonitorFromRect(&saved_area, MONITOR_DEFAULTTONEAREST);
            MONITORINFO monitor_info{sizeof(monitor_info)};
            if (monitor && ::GetMonitorInfo(monitor, &monitor_info)) {
                const RECT& target = monitor_info.rcWork;
                RECT current{};
                if (::GetWindowRect(GetHandle(), &current) &&
                    (current.left != target.left || current.top != target.top ||
                     current.right != target.right || current.bottom != target.bottom)) {
                    ::SetWindowPos(GetHandle(), nullptr,
                        target.left, target.top,
                        target.right - target.left,
                        target.bottom - target.top,
                        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                    BOOST_LOG_TRIVIAL(info)
                        << "MainFrame: corrected maximized restore rectangle to "
                        << target.left << ',' << target.top << ','
                        << target.right << ',' << target.bottom;
                }
            }
        }
        if (canvas) {
            canvas->enable_render(true);
            resume_canvas.reset();
        }
        if (workspace_transition && IsShownOnScreen() && !IsIconized()) {
            // Paint the title bar and present the scene as soon as the layout
            // is stable. The sidebar can finish composing independently.
            constexpr UINT repaint_now = RDW_INVALIDATE | RDW_NOERASE | RDW_ALLCHILDREN | RDW_UPDATENOW;
            if (m_topbar)
                ::RedrawWindow(m_topbar->GetHandle(), nullptr, nullptr, repaint_now);
            // Growing a shaped child invalidates its old surface. Copy the
            // visible part to the frame, outside the sidebar's composition
            // buffer, while the new controls are still being painted.
            if (show_workspace && previous_dock.IsOk()) {
                Sidebar& dock = m_plater->sidebar();
                if (dock.IsShownOnScreen() && dock.GetClientSize().x == previous_dock.GetWidth()) {
                    const wxPoint origin = ScreenToClient(dock.ClientToScreen(wxPoint(0, 0)));
                    wxMemoryDC source(previous_dock);
                    if (HDC dc = ::GetDCEx(GetHandle(), nullptr, DCX_CACHE)) {
                        ::BitBlt(dc, origin.x, origin.y, previous_dock.GetWidth(), previous_dock.GetHeight(),
                                 static_cast<HDC>(source.GetHDC()), 0, 0, SRCCOPY);
                        ::ReleaseDC(GetHandle(), dc);
                    }
                }
            }
            if (canvas && canvas->get_wxglcanvas())
                ::RedrawWindow(canvas->get_wxglcanvas()->GetHandle(), nullptr, nullptr, repaint_now);
            if (show_workspace && m_plater->sidebar().IsShownOnScreen())
                ::RedrawWindow(m_plater->sidebar().GetHandle(), nullptr, nullptr, repaint_now);
            ::RedrawWindow(GetHandle(), nullptr, nullptr, RDW_ALLCHILDREN | RDW_UPDATENOW);
        }
        return result;
    }
    case WM_WINDOWPOSCHANGING: {
        const WXLRESULT result = wxFrame::MSWWindowProc(nMsg, wParam, lParam);
        HWND hwnd = GetHandle();
        auto& pos = *reinterpret_cast<WINDOWPOS*>(lParam);
        if (was_minimized && !::IsIconic(hwnd) && !(pos.flags & SWP_NOSIZE)) {
            // Windows erases the restored surface before WM_SIZE. Keep it out of
            // desktop composition until the synchronous title bar, canvas and
            // sidebar paints finish. Only release a cloak we applied ourselves.
            DWORD cloaked = 0;
            const BOOL cloak = TRUE;
            if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && !cloaked &&
                SUCCEEDED(::DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak)))) {
                CallAfter([this] {
                    const BOOL reveal = FALSE;
                    ::DwmSetWindowAttribute(GetHandle(), DWMWA_CLOAK, &reveal, sizeof(reveal));
                });
            }
        }

        constexpr UINT fixed_geometry = SWP_NOMOVE | SWP_NOSIZE;
        if (!::IsZoomed(hwnd) || ::IsIconic(hwnd) || IsFullScreen() ||
            (pos.flags & fixed_geometry) == fixed_geometry)
            return result;

        // Windows has already translated the proposed maximized rectangle to
        // its destination monitor. Fit the outer frame to that work area so
        // no native resize border remains outside the custom client area.
        RECT current{};
        if (!::GetWindowRect(hwnd, &current))
            return result;
        const LONG x = pos.flags & SWP_NOMOVE ? current.left : pos.x;
        const LONG y = pos.flags & SWP_NOMOVE ? current.top : pos.y;
        const LONG width = pos.flags & SWP_NOSIZE ? current.right - current.left : pos.cx;
        const LONG height = pos.flags & SWP_NOSIZE ? current.bottom - current.top : pos.cy;
        const RECT proposed{x, y, x + width, y + height};

        HMONITOR monitor = ::MonitorFromRect(&proposed, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{sizeof(info)};
        if (monitor && ::GetMonitorInfo(monitor, &info)) {
            pos.x = info.rcWork.left;
            pos.y = info.rcWork.top;
            pos.cx = info.rcWork.right - info.rcWork.left;
            pos.cy = info.rcWork.bottom - info.rcWork.top;
            pos.flags &= ~fixed_geometry;
        }
        return result;
    }
    case WM_GETMINMAXINFO: {
        // Let wxWidgets apply SetMinSize()/SetSizeHints() to ptMinTrackSize first.
        const WXLRESULT result = wxFrame::MSWWindowProc(nMsg, wParam, lParam);

        HWND hWnd = GetHandle();
        HMONITOR monitor = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO monitor_info{sizeof(monitor_info)};
        if (monitor && GetMonitorInfo(monitor, &monitor_info)) {
            MINMAXINFO* min_max_info = reinterpret_cast<MINMAXINFO*>(lParam);
            const RECT& work_area = monitor_info.rcWork;

            const LONG work_width = work_area.right - work_area.left;
            const LONG work_height = work_area.bottom - work_area.top;

            // Windows translates the default maximized bounds to the target
            // monitor. Adjust only the tracking limits for the restored window.
            min_max_info->ptMaxTrackSize.x = std::max(min_max_info->ptMaxTrackSize.x, work_width);
            min_max_info->ptMaxTrackSize.y = std::max(min_max_info->ptMaxTrackSize.y, work_height);

            // Enforce the current toolbar width during native edge dragging too:
            // deferred move/DPI handlers may not have refreshed wx size hints yet.
            if (m_topbar && !IsIconized()) {
                // Reuse work_width already queried from GetMonitorInfo instead of enumerating wxDisplay.
                const int border_width = ClientToWindowSize(wxSize(0, 0)).GetWidth();
                const int toolbar_width = m_topbar->GetMinSize().x;
                const int app_min_x = wxGetApp().get_min_size_ex(this).x;
                const int min_x = std::max(std::min<int>(app_min_x, static_cast<int>(work_width)), toolbar_width + border_width);
                min_max_info->ptMinTrackSize.x = std::max<LONG>(min_max_info->ptMinTrackSize.x, min_x);
            }
        }
        return result;
    }
    case WM_NCACTIVATE: {
        /* Returning 0 from this message disable the window from receiving activate events which is not
        desirable. However When a visual style is not active (?) for this window, "lParam" is a handle to an
        optional update region for the nonclient area of the window. If this parameter is set to -1,
        DefWindowProc does not repaint the nonclient area to reflect the state change. */
        lParam = -1;
        break;
    }
    /* To remove the standard window frame, you must handle the WM_NCCALCSIZE message, specifically when
    its wParam value is TRUE and the return value is 0 */
    case WM_NCCALCSIZE:
        if (wParam) {
            HWND hWnd = GetHandle();
            NCCALCSIZE_PARAMS *sz = reinterpret_cast<NCCALCSIZE_PARAMS *>(lParam);
            const bool is_maximized = ::IsZoomed(hWnd) != FALSE;
            // Keep the previous dock on the right until its complete new frame
            // is ready. The default top-left copy leaves a second sidebar in
            // the middle of a newly maximized OpenGL view.
            const auto preserve_right_edge = [&]() -> WXLRESULT {
                if ((is_maximized == was_maximized && IsFullScreen() == was_fullscreen) ||
                    was_minimized || ::IsIconic(hWnd) || !m_plater || !m_plater->IsShownOnScreen() ||
                    m_plater->get_sidebar_docking_state() != Sidebar::Right || m_plater->is_sidebar_collapsed())
                    return 0;
                const RECT& client = sz->rgrc[0];
                RECT& source = sz->rgrc[2];
                const LONG width = std::min<LONG>(m_plater->sidebar().GetSize().x,
                    std::min(client.right - client.left, source.right - source.left));
                const LONG top = m_topbar ? m_topbar->GetSize().y : 0;
                const LONG height = std::min(client.bottom - client.top, source.bottom - source.top) - top;
                if (width <= 0 || height <= 0)
                    return 0;
                if (client.right - client.left > source.right - source.left && !expanding_dock.IsOk()) {
                    // Only retain the dock on expansion, at its original scale.
                    // Read the composed frame, including the child controls.
                    const wxSize size(width, height);
                    wxBitmap pixels(size, 24);
                    if (pixels.IsOk()) {
                        wxClientDC from(this);
                        wxMemoryDC into(pixels);
                        if (into.Blit(wxPoint(0, 0), size, &from, wxPoint(source.right - source.left - width, top)))
                            expanding_dock = pixels;
                    }
                }
                source.left = source.right - width;
                source.top += top;
                source.bottom = source.top + height;
                sz->rgrc[1] = {client.right - width, client.top + top, client.right, client.top + top + height};
                return WVR_VALIDRECTS;
            };
            if (IsFullScreen())
                return preserve_right_edge();
            if (is_maximized) {
                // The native maximized frame can extend beyond the work area.
                // Use the proposed bounds to select the destination monitor.
                HMONITOR monitor = ::MonitorFromRect(&sz->rgrc[0], MONITOR_DEFAULTTONEAREST);
                MONITORINFO monitor_info{sizeof(monitor_info)};
                RECT client{};
                if (monitor && ::GetMonitorInfo(monitor, &monitor_info) &&
                    ::IntersectRect(&client, &sz->rgrc[0], &monitor_info.rcWork))
                    sz->rgrc[0] = client;
                return preserve_right_edge();
            }

            // A restored window can be on a monitor with a different DPI from the system.
            // Resolve the DPI-aware API at runtime for older Windows versions.
            using AdjustForDpi = BOOL (WINAPI *)(LPRECT, DWORD, BOOL, DWORD, UINT);
            static const auto adjust_for_dpi = reinterpret_cast<AdjustForDpi>(
                ::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi"));
            const DWORD style = static_cast<DWORD>(::GetWindowLongPtr(hWnd, GWL_STYLE)) & ~WS_CAPTION;
            const int dpi = get_dpi_for_window(this);
            RECT border{};
            if (!adjust_for_dpi || dpi <= 0 || !adjust_for_dpi(&border, style, FALSE, 0, dpi)) {
                border = {};
                ::AdjustWindowRectEx(&border, style, FALSE, 0);
            }

            // Preserve the resize border in restored mode. Only one pixel is reserved at
            // the top so the custom titlebar reaches the top edge without a native caption.
            sz->rgrc[0].top += 1;
            sz->rgrc[0].left -= border.left;
            sz->rgrc[0].right -= border.right;
            sz->rgrc[0].bottom -= border.bottom;
            return preserve_right_edge();
        }
        break;
        
    case WM_COPYDATA: {
        const COPYDATASTRUCT* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
        if (cds && cds->lpData && cds->cbData >= sizeof(wchar_t)) {
            const wchar_t* wptr = static_cast<const wchar_t*>(cds->lpData);
            size_t         wlen = cds->cbData / sizeof(wchar_t);
            if (wlen && wptr[wlen - 1] == L'\0')
                --wlen;

            std::wstring wmsg(wptr, wlen);
            std::string  msg = boost::nowide::narrow(wmsg);

            if (msg.rfind("CP_", 0) == 0) {
                wxGetApp().on_interinstance_message(msg);
                return 0; 
            }
        }
        break;
    }
    }
    return wxFrame::MSWWindowProc(nMsg, wParam, lParam);
}

#endif

void  MainFrame::show_log_window()
{
    m_log_window = new wxLogWindow(this, _L("Logging"), true, false);
    m_log_window->Show();
}

void MainFrame::switch_to_device_page()
{
    static bool switching = false;
    if (switching) {
        return;
    }
        
    if (!m_tabpanel) {
        return;
    }

    // 如果已经在设备页，就不重复切换
    if (m_tabpanel->GetSelection() == tpDeviceMgr) {
        return;
    }

    // 否则投递事件，切换到设备页
    wxCommandEvent e(wxCUSTOMEVT_NOTEBOOK_SEL_CHANGED);
    e.SetId(tpDeviceMgr);
    wxPostEvent(this->topbar(), e);

    CallAfter([&]() { switching = false; });
}


//BBS GUI refactor: remove unused layout new/dlg
void MainFrame::update_layout()
{
    auto restore_to_creation = [this]() {
        auto clean_sizer = [](wxSizer* sizer) {
            while (!sizer->GetChildren().IsEmpty()) {
                sizer->Detach(0);
            }
        };

        // On Linux m_plater needs to be removed from m_tabpanel before to reparent it
        int plater_page_id = m_tabpanel->FindPage(m_plater);
        if (plater_page_id != wxNOT_FOUND)
            m_tabpanel->RemovePage(plater_page_id);

        if (m_plater->GetParent() != this)
            m_plater->Reparent(this);

        if (m_tabpanel->GetParent() != this)
            m_tabpanel->Reparent(this);

        plater_page_id = (m_plater_page != nullptr) ? m_tabpanel->FindPage(m_plater_page) : wxNOT_FOUND;
        if (plater_page_id != wxNOT_FOUND) {
            m_tabpanel->DeletePage(plater_page_id);
            m_plater_page = nullptr;
        }

        clean_sizer(m_main_sizer);
        clean_sizer(m_settings_dialog.GetSizer());

        if (m_settings_dialog.IsShown())
            m_settings_dialog.Close();

        m_tabpanel->Hide();
        m_plater->Hide();

        Layout();
    };

    //BBS GUI refactor: remove unused layout new/dlg
    //ESettingsLayout layout = wxGetApp().is_gcode_viewer() ? ESettingsLayout::GCodeViewer : ESettingsLayout::Old;
    ESettingsLayout layout =  ESettingsLayout::Old;

    if (m_layout == layout)
        return;

    wxBusyCursor busy;

    Freeze();

    // Remove old settings
    if (m_layout != ESettingsLayout::Unknown)
        restore_to_creation();

    ESettingsLayout old_layout = m_layout;
    m_layout = layout;

    // From the very beginning the Print settings should be selected
    //m_last_selected_tab = m_layout == ESettingsLayout::Dlg ? 0 : 1;
    m_last_selected_tab = 1;

    // Set new settings
    switch (m_layout)
    {
    case ESettingsLayout::Old:
    {
        m_plater->Reparent(m_tabpanel);
        if (m_webmodellibrary_view) {
            m_tabpanel->InsertPage(tpOnlineModel, m_webmodellibrary_view, _L("Online Models"), std::string("tab_online_model_active"),
                                   std::string("tab_online_model_active"), false);
        }

        m_tabpanel->InsertPage(tp3DEditor, m_plater, _L("Prepare"), std::string("tab_3d_active"), std::string("tab_3d_active"), false);
        m_tabpanel->InsertPage(tpPreview, m_plater, _L("Preview"), std::string("tab_preview_active"), std::string("tab_preview_active"), false);
        m_main_sizer->Add(m_tabpanel, 1, wxEXPAND | wxTOP, 0);

        m_tabpanel->Bind(wxCUSTOMEVT_NOTEBOOK_SEL_CHANGED, [this](wxCommandEvent& evt)
        {
            if (evt.GetId() == tp3DEditor){
                AnalyticsEventPayload payload;
                payload.type = AnalyticsDataEventType::ANALYTICS_PREPARE;
                AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);
                if (!preview_only_hint())
                    return;

                m_plater->update(true);
            }
            else if (evt.GetId() == tpPreview) {
                AnalyticsEventPayload payload;
                payload.type = AnalyticsDataEventType::ANALYTICS_PREVIEW;
                AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);
            }
            else if (evt.GetId() == tpDeviceMgr){ 
                AnalyticsEventPayload payload;
                payload.type = AnalyticsDataEventType::ANALYTICS_DEVICE;
                AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);
                if (m_printer_mgr_view) {
                    m_printer_mgr_view->on_switch_to_device_page();
                }
            } else if (evt.GetId() == tpOnlineModel) {
                AnalyticsEventPayload payload;
                payload.type = AnalyticsDataEventType::ANALYTICS_ONLINE_MODELS;
                AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);
                if (m_webmodellibrary_view) {
                    //click online  models
                    AnalyticsDataUploadManager::uploadSlice822ClickEvent("online_models");
                    // 切换到在线模型时不刷新 UA；仅在登录状态变更时由 GUI_App 触发更新

                    // 首次进入在线模型时加载默认页面；以视图实例状态为准，避免语言切换重建 GUI 后不加载的问题
                    ensure_web_model_view_ready(m_webmodellibrary_view);
                }
            } else if (evt.GetId() == tpFilamentMgr) {
                select_tab(tpFilamentMgr);
                return;
            } else if (evt.GetId() == tpAICreation) {
                AnalyticsEventPayload payload;
                payload.type = AnalyticsDataEventType::ANALYTICS_TAB_MAKENOW;
                AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);
                // Resolve the window ID before passing the page index to Notebook.
                select_tab(tpAICreation);
                return;
            }
            evt.Skip();
        });

        m_plater->Show();
        m_tabpanel->Show();

        break;
    }
    case ESettingsLayout::GCodeViewer:
    {
        m_main_sizer->Add(m_plater, 1, wxEXPAND);
        //BBS: add bed exclude area
        m_plater->set_bed_shape({ { 0.0, 0.0 }, { 200.0, 0.0 }, { 200.0, 200.0 }, { 0.0, 200.0 } }, {}, 0.0, {}, {}, true);
        m_plater->get_collapse_toolbar().set_enabled(false);
        m_plater->enable_sidebar(false);
        m_plater->Show();
        break;
    }
    default:
        break;
    }

    //BBS GUI refactor: remove unused layout new/dlg
//#ifdef __APPLE__
//    // Using SetMinSize() on Mac messes up the window position in some cases
//    // cf. https://groups.google.com/forum/#!topic/wx-users/yUKPBBfXWO0
//    // So, if we haven't possibility to set MinSize() for the MainFrame,
//    // set the MinSize() as a half of regular  for the m_plater and m_tabpanel, when settings layout is in slNew mode
//    // Otherwise, MainFrame will be maximized by height
//    if (m_layout == ESettingsLayout::New) {
//        wxSize size = wxGetApp().get_min_size();
//        size.SetHeight(int(0.5 * size.GetHeight()));
//        m_plater->SetMinSize(size);
//        m_tabpanel->SetMinSize(size);
//    }
//#endif

#ifdef __APPLE__
    m_plater->sidebar().change_top_border_for_mode_sizer(m_layout != ESettingsLayout::Old);
#endif

    Layout();
    Thaw();
}

// Called when closing the application and when switching the application language.
void MainFrame::shutdown()
{
    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " start";

    if (m_plater)
        m_plater->set_ai_sidebar_host();

    // Tear down the floating/embedded AI chat windows while the main window
    // hierarchy is still valid. In particular, a floating MCPChatPanel may
    // remember an embedded parent owned by Plater, which must not be accessed
    // once wxWidgets starts destroying the main frame's children.
    DestroyAIChatPanelsForGUIRecreate();

    // BBS: backup
    Slic3r::set_backup_callback(nullptr);
#ifdef _WIN32
	if (m_hDeviceNotify) {
		::UnregisterDeviceNotification(HDEVNOTIFY(m_hDeviceNotify));
		m_hDeviceNotify = nullptr;
	}
 	if (m_ulSHChangeNotifyRegister) {
        SHChangeNotifyDeregister(m_ulSHChangeNotifyRegister);
        m_ulSHChangeNotifyRegister = 0;
 	}
#endif // _WIN32

    if (m_plater != nullptr) {
        m_plater->get_ui_job_worker().cancel_all();

        // Unbinding of wxWidgets event handling in canvases needs to be done here because on MAC,
        // when closing the application using Command+Q, a mouse event is triggered after this lambda is completed,
        // causing a crash
        m_plater->unbind_canvas_event_handlers();

        // Cleanup of canvases' volumes needs to be done here or a crash may happen on some Linux Debian flavours
        m_plater->reset_canvas_volumes();
    }

    // Weird things happen as the Paint messages are floating around the windows being destructed.
    // Avoid the Paint messages by hiding the main window.
    // Also the application closes much faster without these unnecessary screen refreshes.
    // In addition, there were some crashes due to the Paint events sent to already destructed windows.
    this->Show(false);

    if (m_settings_dialog.IsShown())
        // call Close() to trigger call to lambda defined into GUI_App::persist_window_geometry()
        m_settings_dialog.Close();

    if (m_plater != nullptr) {
        // Stop the background thread (Windows and Linux).
        // Disconnect from a 3DConnextion driver (OSX).
        m_plater->get_mouse3d_controller().shutdown();
        // Store the device parameter database back to appconfig.
        m_plater->get_mouse3d_controller().save_config(*wxGetApp().app_config);
    }

    // stop agent
    NetworkAgent* agent = wxGetApp().getAgent();
    if (agent)
        agent->track_enable(false);

    // Stop the background thread of the removable drive manager, so that no new updates will be sent to the Plater.
    //wxGetApp().removable_drive_manager()->shutdown();
	//stop listening for messages from other instances
	wxGetApp().other_instance_message_handler()->shutdown(this);
    // Save the slic3r.ini.Usually the ini file is saved from "on idle" callback,
    // but in rare cases it may not have been called yet.
    if(wxGetApp().app_config->dirty())
        wxGetApp().app_config->save();
//         if (m_plater)
//             m_plater->print = undef;
//         Slic3r::GUI::deregister_on_request_update_callback();

    // set to null tabs and a plater
    // to avoid any manipulations with them from App->wxEVT_IDLE after of the mainframe closing
    wxGetApp().tabs_list.clear();
    wxGetApp().model_tabs_list.clear();
    wxGetApp().shutdown();
    // BBS: why clear ?
    //wxGetApp().plater_ = nullptr;

    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " end";
    boost::log::core::get()->flush();
}

void MainFrame::destroy_webviews_for_recreate()
{
    auto destroy_view = [this](auto*& view) {
        if (view == nullptr)
            return;

        const int page_idx = m_tabpanel ? m_tabpanel->FindPage(view) : wxNOT_FOUND;
        if (page_idx != wxNOT_FOUND)
            m_tabpanel->RemovePage(page_idx);

        // Removing a page can dispatch another selection event and move the dock.
        // Restore it after removal so the page never destroys the shared controls.
        if (m_plater)
            m_plater->set_ai_sidebar_host();
        view->Destroy();
        view = nullptr;
    };

    destroy_view(m_webview);
    destroy_view(m_webmodellibrary_view);
    destroy_view(m_ai_creation_view);
    destroy_view(m_printer_view);
    destroy_view(m_printer_mgr_view);
    destroy_view(m_filament_mgr_view);
}

void MainFrame::update_model_webviews_user_agent()
{
    if (m_webmodellibrary_view)
        m_webmodellibrary_view->UpdateUserAgent();
    if (m_ai_creation_view)
        m_ai_creation_view->UpdateUserAgent();
}

void MainFrame::update_filament_tab_ui()
{
    wxGetApp().get_tab(Preset::Type::TYPE_FILAMENT)->reload_config();
    wxGetApp().get_tab(Preset::Type::TYPE_FILAMENT)->update_dirty();
    wxGetApp().get_tab(Preset::Type::TYPE_FILAMENT)->update_tab_ui();
}

void MainFrame::update_title()
{
    return;
}

void MainFrame::show_publish_button(bool show)
{
    // m_publish_btn->Show(show);
    // Layout();
}

void MainFrame::update_title_colour_after_set_title()
{
#ifdef __APPLE__
    set_title_colour_after_set_title(GetHandle());
#endif
}

void MainFrame::show_option(bool show)
{
    if (!this) { return; }
    if (!show) {
        if (m_slice_btn->IsShown()) {
            m_slice_btn->Hide();
            m_print_btn->Hide();
            m_slice_option_btn->Hide();
            m_print_option_btn->Hide();
            Layout();
        }
    } else {
        if (!m_slice_btn->IsShown()) {
            m_slice_btn->Show();
            m_print_btn->Show();
            m_slice_option_btn->Show();
            m_print_option_btn->Show();
            Layout();
        }
    }
}
void  MainFrame::trackEvent(const std::string& event, const std::string& data)
{
    try{
       nlohmann::json commandJson;
        commandJson["command"] = "track";
        commandJson["event"] = event;
        commandJson["data"] = json::parse(data);
        wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));
        if(m_webview)
            m_webview->RunScript(strJS.ToStdString());
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "MainFrame::trackEvent: " << e.what();
    }
    
}
void MainFrame::init_tabpanel() {
    // wxNB_NOPAGETHEME: Disable Windows Vista theme for the Notebook background. The theme performance is terrible on
    // Windows 10 with multiple high resolution displays connected.
    // BBS
    wxBoxSizer *side_tools = create_side_tools();
    m_tabpanel = new Notebook(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, side_tools,
                              wxNB_TOP | wxTAB_TRAVERSAL | wxNB_NOPAGETHEME);
    m_tabpanel->SetBackgroundColour(*wxWHITE);

#ifndef __WXOSX__ // Don't call SetFont under OSX to avoid name cutting in ObjectList
    m_tabpanel->SetFont(Slic3r::GUI::wxGetApp().normal_font());
#endif
    m_tabpanel->Hide();
    m_settings_dialog.set_tabpanel(m_tabpanel);

#ifdef __WXMSW__
    m_tabpanel->Bind(wxEVT_BOOKCTRL_PAGE_CHANGED, [this](wxBookCtrlEvent& e) {
#else
    m_tabpanel->Bind(wxEVT_NOTEBOOK_PAGE_CHANGED, [this](wxBookCtrlEvent& e) {
#endif
        //BBS
        wxWindow* panel = m_tabpanel->GetCurrentPage();
        if (panel == m_filament_mgr_view && m_filament_mgr_view &&
            e.GetOldSelection() != wxNOT_FOUND && e.GetOldSelection() != e.GetSelection())
            m_filament_mgr_view->notify_tab_activated();
        if (m_plater) {
            const bool ai_sidebar_host = panel == m_printer_mgr_view || panel == m_webmodellibrary_view ||
                                         panel == m_ai_creation_view || panel == m_filament_mgr_view;
            m_plater->set_ai_sidebar_host(ai_sidebar_host ? panel : nullptr);
        }
        int sel = m_tabpanel->GetSelection();
        std::cout<<"select:"<<sel<<std::endl;
        //wxString page_text = m_tabpanel->GetPageText(sel);
        m_last_selected_tab = m_tabpanel->GetSelection();
        // Keep topbar tabs (BBLTopbar::m_tabCtrol) in sync with the current notebook page.
        if (m_topbar) {
            size_t topbar_sel = static_cast<size_t>(sel);
            if (panel == m_printer_mgr_view)
                topbar_sel = static_cast<size_t>(tpDeviceMgr);
            else if (panel == m_filament_mgr_view)
                topbar_sel = static_cast<size_t>(tpFilamentMgr);
            else if (panel == m_webmodellibrary_view)
            {
                topbar_sel = static_cast<size_t>(tpOnlineModel);
                ensure_web_model_view_ready(m_webmodellibrary_view);
            }
            else if (panel == m_ai_creation_view)
            {
                topbar_sel = static_cast<size_t>(tpAICreation);
                ensure_web_model_view_ready(m_ai_creation_view);
            }
            else if (panel == m_webview)
                topbar_sel = static_cast<size_t>(tpHome);
            m_topbar->SetSelection(topbar_sel);
        }
        if (panel == m_plater) {
            const bool switching_canvas = (sel == tp3DEditor && e.GetOldSelection() == tpPreview) ||
                                          (sel == tpPreview && e.GetOldSelection() == tp3DEditor);
            if (sel == tp3DEditor) {
                if (m_tab_event_enabled) {
                    m_plater->CallAfter([this] {
                        // A project load may have selected Preview since this
                        // page change. Do not apply an obsolete Prepare event.
                        if (m_tabpanel->GetSelection() == tp3DEditor &&
                            m_tabpanel->GetCurrentPage() == m_plater)
                            m_plater->select_view_3D("3D");
                    });
                }
                m_plater->close_checked_3rd_filament_vendor_tip();

            }
            else if (sel == tpPreview) {

				bool enslice = m_slice_btn->IsEnabled();
                if (enslice) {
                    wxGetApp().check_user_lite_mode_dlg();
				}

                if (m_tab_event_enabled) {
                    m_plater->CallAfter([this] {
                        if (m_tabpanel->GetSelection() == tpPreview &&
                            m_tabpanel->GetCurrentPage() == m_plater)
                            m_plater->select_view_3D("Preview", false);
                    });
                }
#if CUSTOM_CXCLOUD
                UpdateParams::getInstance().closeParamsUpdateTip();
#endif
            }
            if ((sel == tp3DEditor || sel == tpPreview) && (!switching_canvas || !m_param_panel->get_current_tab()))
                m_param_panel->OnActivate();
        }
        //else if (panel == m_param_panel)
        //    m_param_panel->OnActivate();
        
#ifndef __APPLE__
        if (sel == tp3DEditor) {
            //m_topbar->EnableUndoRedoItems();
        }
        else {
            //m_topbar->DisableUndoRedoItems();
        }
#endif

        if (panel)
            panel->SetFocus();

        /*switch (sel) {
        case TabPosition::tpHome:
            show_option(false);
            break;
        case TabPosition::tp3DEditor:
            show_option(true);
            break;
        case TabPosition::tpPreview:
            show_option(true);
            break;
        case TabPosition::tpMonitor:
            show_option(false);
            break;
        default:
            show_option(false);
            break;
        }*/
    });

    if (wxGetApp().is_editor()) {

        m_webview         = new WebViewPanel(m_tabpanel);
#if !AUTO_CONVERT_3MF
        Bind(EVT_LOAD_URL, [this](wxCommandEvent &evt) {
            wxString url = evt.GetString();
            select_tab(MainFrame::tpHome);
            m_webview->load_url(url);
        });
#endif
        m_tabpanel->AddPage(m_webview, "", "tab_home_active", "tab_home_active", false);

        m_param_panel = new ProcessParamsPanel(m_tabpanel, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL);
        //m_param_panel->create_image_tooltip_panel();
        m_param_panel->set_border_panel_color(wxColour(49, 139, 86));
    }

    m_plater = new Plater(this, this);
#ifdef __WXMSW__
    SetBackgroundColour(m_plater->GetBackgroundColour());
#else
    m_plater->SetBackgroundColour(*wxWHITE);
#endif
    m_plater->Hide();

    wxGetApp().plater_ = m_plater;
    // Model-dependent sidebar controls can now safely read the completed Plater.
    m_plater->sidebar().schedule_texture_mapping_panel_refresh();

    create_preset_tabs();

        //BBS add pages
    //m_monitor = new MonitorPanel(m_tabpanel, wxID_ANY, wxDefaultPosition, wxDefaultSize);
    //m_monitor->SetBackgroundColour(*wxWHITE);
    //m_tabpanel->AddPage(m_monitor, _L("Device"), std::string("tab_monitor_active"), std::string("tab_monitor_active"), false);
    /*
    m_printer_view = new PrinterWebView(m_tabpanel);
    Bind(EVT_LOAD_PRINTER_URL, [this](LoadPrinterViewEvent &evt) {
        wxString url = evt.GetString();
        wxString key = evt.GetAPIkey();
        //select_tab(MainFrame::tpMonitor);
        m_printer_view->load_url(url, key);
    });
    m_printer_view->Hide();
    */
    m_webmodellibrary_view = new WebModelLibraryView(m_tabpanel);
    m_webmodellibrary_view->SetId(MainFrame::tpOnlineModel);
    m_webmodellibrary_view->Hide();
    // New device management object
    m_printer_mgr_view = new PrinterMgrView(m_tabpanel);
    m_printer_mgr_view->SetId(MainFrame::tpDeviceMgr);
    m_tabpanel->AddPage(m_printer_mgr_view, _L("Device"), std::string("tab_monitor_active"), std::string("tab_monitor_active"), false);
    m_printer_mgr_view->Hide();

    // Append the page so existing notebook indices stay stable. The topbar uses its window ID.
    m_ai_creation_view = new WebModelLibraryView(m_tabpanel);
    m_ai_creation_view->SetId(tpAICreation);
    m_ai_creation_view->SetStartPage(wxString::FromUTF8(get_ai_creation_webaddress()));
    m_tabpanel->AddPage(m_ai_creation_view, _L("AI Creation"), "tab_ai_creation_active", "tab_ai_creation", false);
    m_ai_creation_view->Hide();
    m_filament_mgr_view = new FilamentMgrView(m_tabpanel);
    m_filament_mgr_view->SetId(tpFilamentMgr);
    m_tabpanel->AddPage(m_filament_mgr_view, _L("Filament Library"), "", "", false);
    m_filament_mgr_view->Hide();
    if(m_plater) {
        m_plater->create_send_to_printer_dlg();  // BBS : pre create the send dialog on program startup
    }

    //if (wxGetApp().is_enable_multi_machine()) {
    //    m_multi_machine = new MultiMachinePage(m_tabpanel, wxID_ANY, wxDefaultPosition, wxDefaultSize);
    //    m_multi_machine->SetBackgroundColour(*wxWHITE);
        // TODO: change the bitmap
    //    m_tabpanel->AddPage(m_multi_machine, _L("Multi-device"), std::string("tab_multi_active"), std::string("tab_multi_active"), false);
    //}

    //m_project = new ProjectPanel(m_tabpanel, wxID_ANY, wxDefaultPosition, wxDefaultSize);
    //m_project->SetBackgroundColour(*wxWHITE);
    //m_tabpanel->AddPage(m_project, _L("Project"), std::string("tab_auxiliary_active"), std::string("tab_auxiliary_active"), false);

    //m_calibration = new CalibrationPanel(m_tabpanel, wxID_ANY, wxDefaultPosition, wxDefaultSize);
    //m_calibration->SetBackgroundColour(*wxWHITE);
    //m_tabpanel->AddPage(m_calibration, _L("Calibration"), std::string("tab_calibration_active"), std::string("tab_calibration_active"), false);

    if (m_plater) {
        // load initial config
        auto full_config = wxGetApp().preset_bundle->full_config();
        m_plater->on_config_change(full_config);

        // Show a correct number of filament fields.
        // nozzle_diameter is undefined when SLA printer is selected
        // BBS
        if (full_config.has("filament_colour")) {
            m_plater->on_filaments_change(wxGetApp().preset_bundle->filament_presets.size());
        }
    }
}

// SoftFever
void MainFrame::show_device(bool bBBLPrinter) {
    auto idx = -1;
    if (bBBLPrinter) {
        //if (m_tabpanel->FindPage(m_monitor) != wxNOT_FOUND)
        //    return;
        // Remove printer view
        //if ((idx = m_tabpanel->FindPage(m_printer_view)) != wxNOT_FOUND) {
        //    m_printer_view->Show(false);
        //    m_tabpanel->RemovePage(idx);
        //}

        // Create/insert monitor page
        /*if (!m_monitor) {
            m_monitor = new MonitorPanel(m_tabpanel, wxID_ANY, wxDefaultPosition, wxDefaultSize);
            m_monitor->SetBackgroundColour(*wxWHITE);
        }
        m_monitor->Show(false);
        
        m_tabpanel->InsertPage(tpMonitor, m_monitor, _L("Device"), std::string("tab_monitor_active"), std::string("tab_monitor_active"));
        */
        /*if (wxGetApp().is_enable_multi_machine()) {
            if (!m_multi_machine) {
                m_multi_machine = new MultiMachinePage(m_tabpanel, wxID_ANY, wxDefaultPosition, wxDefaultSize);
                m_multi_machine->SetBackgroundColour(*wxWHITE);
            }
            // TODO: change the bitmap
            m_multi_machine->Show(false);
            m_tabpanel->InsertPage(tpMultiDevice, m_multi_machine, _L("Multi-device"), std::string("tab_multi_active"),
                                   std::string("tab_multi_active"), false);
        }*/
        //if (!m_calibration) {
        //    m_calibration = new CalibrationPanel(m_tabpanel, wxID_ANY, wxDefaultPosition, wxDefaultSize);
        //    m_calibration->SetBackgroundColour(*wxWHITE);
        //}
        //m_calibration->Show(false);
        //m_tabpanel->InsertPage(tpCalibration, m_calibration, _L("Calibration"), std::string("tab_calibration_active"),
        //                       std::string("tab_calibration_active"), false);

#ifdef _MSW_DARK_MODE
        wxGetApp().UpdateDarkUIWin(this);
#endif // _MSW_DARK_MODE

    } else {
        //if (m_tabpanel->FindPage(m_printer_view) != wxNOT_FOUND)
        //    return;

        //if ((idx = m_tabpanel->FindPage(m_calibration)) != wxNOT_FOUND) {
        //    m_calibration->Show(false);
        //    m_tabpanel->RemovePage(idx);
        //}
        /*if ((idx = m_tabpanel->FindPage(m_multi_machine)) != wxNOT_FOUND) {
            m_multi_machine->Show(false);
            m_tabpanel->RemovePage(idx);
        }*/
        /*if ((idx = m_tabpanel->FindPage(m_monitor)) != wxNOT_FOUND) {
            m_monitor->Show(false);
            m_tabpanel->RemovePage(idx);
        }
        if (m_printer_view == nullptr) {
            m_printer_view = new PrinterWebView(m_tabpanel);
            Bind(EVT_LOAD_PRINTER_URL, [this](LoadPrinterViewEvent& evt) {
                wxString url = evt.GetString();
                wxString key = evt.GetAPIkey();
                // select_tab(MainFrame::tpMonitor);
                m_printer_view->load_url(url, key);
            });
        }
        m_printer_view->Show(false);
        m_tabpanel->InsertPage(tpMonitor, m_printer_view, _L("Device"), std::string("tab_monitor_active"),
                               std::string("tab_monitor_active"));
                               */
    }
}

void MainFrame::set_content_visible(bool visible)
{
    if (visible)
    {
        m_topbar->Show();
        m_plater->Show();
        //m_param_panel->Show();
        //auto flag = GetWindowStyleFlag();
        //flag |= wxRESIZE_BORDER;
        //SetWindowStyleFlag(flag);
    }
    else {
        m_topbar->Hide();
        m_plater->Hide();
        //m_param_panel->Hide();

        //auto flag = GetWindowStyleFlag();
        //flag &= ~wxRESIZE_BORDER;
        //SetWindowStyleFlag(flag);
    }
}

bool MainFrame::preview_only_hint()
{
    // ShowModal and new_project can dispatch further tab events.
    if (m_preview_only_transition_in_progress) {
        BOOST_LOG_TRIVIAL(warning) << "Ignoring Prepare request while preview-only confirmation is active";
        return false;
    }

    if (m_plater && (m_plater->only_gcode_mode() || (m_plater->using_exported_file()))) {
        m_preview_only_transition_in_progress = true;
        Slic3r::ScopeGuard reset_transition([this] { m_preview_only_transition_in_progress = false; });
        BOOST_LOG_TRIVIAL(info) << boost::format("skipped tab switch from %1% to %2% in preview mode")%m_tabpanel->GetSelection() %tp3DEditor;

        bool confirmed = false;
        ConfirmBeforeSendDialog confirm_dlg(this, wxID_ANY, _L("Warning"));
        confirm_dlg.Bind(EVT_SECONDARY_CHECK_CONFIRM, [&confirmed](wxCommandEvent&) {
            confirmed = true;
        });
        confirm_dlg.update_btn_label(_L("Yes"), _L("No"));
        auto filename = m_plater->get_preview_only_filename();

        confirm_dlg.update_text(from_u8(filename) + " " + _L("will be closed before creating a new model. Do you want to continue?"));
        confirm_dlg.on_show();
        if (confirmed && m_plater->new_project() != wxID_CANCEL)
            return true;

        // Keep Preview selected if either confirmation was cancelled.
        this->m_topbar->SetSelection(tpPreview);

        return false;
    }

    return true;
}

#ifdef WIN32
void MainFrame::register_win32_callbacks()
{
    //static GUID GUID_DEVINTERFACE_USB_DEVICE  = { 0xA5DCBF10, 0x6530, 0x11D2, 0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED };
    //static GUID GUID_DEVINTERFACE_DISK        = { 0x53f56307, 0xb6bf, 0x11d0, 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b };
    //static GUID GUID_DEVINTERFACE_VOLUME      = { 0x71a27cdd, 0x812a, 0x11d0, 0xbe, 0xc7, 0x08, 0x00, 0x2b, 0xe2, 0x09, 0x2f };
    static GUID GUID_DEVINTERFACE_HID           = { 0x4D1E55B2, 0xF16F, 0x11CF, 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 };

    // Register USB HID (Human Interface Devices) notifications to trigger the 3DConnexion enumeration.
    DEV_BROADCAST_DEVICEINTERFACE NotificationFilter = { 0 };
    NotificationFilter.dbcc_size = sizeof(DEV_BROADCAST_DEVICEINTERFACE);
    NotificationFilter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    NotificationFilter.dbcc_classguid = GUID_DEVINTERFACE_HID;
    m_hDeviceNotify = ::RegisterDeviceNotification(this->GetHWND(), &NotificationFilter, DEVICE_NOTIFY_WINDOW_HANDLE);

// or register for file handle change?
//      DEV_BROADCAST_HANDLE NotificationFilter = { 0 };
//      NotificationFilter.dbch_size = sizeof(DEV_BROADCAST_HANDLE);
//      NotificationFilter.dbch_devicetype = DBT_DEVTYP_HANDLE;

    // Using Win32 Shell API to register for media insert / removal events.
    LPITEMIDLIST ppidl;
    if (SHGetSpecialFolderLocation(this->GetHWND(), CSIDL_DESKTOP, &ppidl) == NOERROR) {
        SHChangeNotifyEntry shCNE;
        shCNE.pidl       = ppidl;
        shCNE.fRecursive = TRUE;
        // Returns a positive integer registration identifier (ID).
        // Returns zero if out of memory or in response to invalid parameters.
        m_ulSHChangeNotifyRegister = SHChangeNotifyRegister(this->GetHWND(),        // Hwnd to receive notification
            SHCNE_DISKEVENTS,                                                       // Event types of interest (sources)
            SHCNE_MEDIAINSERTED | SHCNE_MEDIAREMOVED,
            //SHCNE_UPDATEITEM,                                                     // Events of interest - use SHCNE_ALLEVENTS for all events
            WM_USER_MEDIACHANGED,                                                   // Notification message to be sent upon the event
            1,                                                                      // Number of entries in the pfsne array
            &shCNE);                                                                // Array of SHChangeNotifyEntry structures that
                                                                                    // contain the notifications. This array should
                                                                                    // always be set to one when calling SHChnageNotifyRegister
                                                                                    // or SHChangeNotifyDeregister will not work properly.
        assert(m_ulSHChangeNotifyRegister != 0);    // Shell notification failed
    } else {
        // Failed to get desktop location
        assert(false);
    }

    {
        static constexpr int device_count = 1;
        RAWINPUTDEVICE devices[device_count] = { 0 };
        // multi-axis mouse (SpaceNavigator, etc.)
        devices[0].usUsagePage = 0x01;
        devices[0].usUsage = 0x08;
        if (! RegisterRawInputDevices(devices, device_count, sizeof(RAWINPUTDEVICE)))
            BOOST_LOG_TRIVIAL(error) << "RegisterRawInputDevices failed";
    }
}
#endif // _WIN32

void MainFrame::create_preset_tabs()
{
    wxGetApp().update_label_colours_from_appconfig();

    //BBS: GUI refactor
    //m_param_panel = new ParamsPanel(m_tabpanel, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL);
    m_param_dialog = new ParamsDialog(this);
    m_printer_dialog = new PrinterDialog(m_plater);

    //m_param_dialog->SetSize({ 130 * em_unit(), 66 * em_unit() });

    add_created_tab(new TabPrint(m_param_panel), "cog");
    add_created_tab(new TabPrintPlate(m_param_panel), "cog");
    add_created_tab(new TabPrintObject(m_param_panel), "cog");
    add_created_tab(new TabPrintPart(m_param_panel), "cog");
    add_created_tab(new TabPrintLayer(m_param_panel), "cog");
    add_created_tab(new TabFilament(m_param_dialog->panel()), "spool");
    /* BBS work around to avoid appearance bug */
    //add_created_tab(new TabSLAPrint(m_param_panel));
    //add_created_tab(new TabSLAMaterial(m_param_panel));
    add_created_tab(new TabPrinter(m_param_dialog->panel()), "printer");

    m_param_panel->rebuild_panels();
    m_param_dialog->panel()->rebuild_panels();
    //m_tabpanel->AddPage(m_param_panel, "Parameters", "notebook_presets_active");
    //m_tabpanel->InsertPage(tpSettings, m_param_panel, _L("Parameters"), std::string("cog"));
}

void MainFrame::add_created_tab(Tab* panel,  const std::string& bmp_name /*= ""*/)
{
    panel->create_preset_tab();

    if (panel->type() == Preset::TYPE_PLATE) {
        wxGetApp().tabs_list.pop_back();
        wxGetApp().plate_tab = panel;
   }
    // BBS: model config
    if (panel->type() == Preset::TYPE_MODEL) {
        wxGetApp().tabs_list.pop_back();
        wxGetApp().model_tabs_list.push_back(panel);
    }
}

bool MainFrame::is_active_and_shown_tab(wxPanel* panel)
{
    if (panel == m_param_panel)
        panel = m_plater;
    else
        return m_param_dialog->IsEditing();

    if (m_tabpanel->GetCurrentPage() != panel)
        return false;
    return true;
}

bool MainFrame::can_start_new_project() const
{
    /*return m_plater && (!m_plater->get_project_filename(".3mf").IsEmpty() ||
                        GetTitle().StartsWith('*')||
                        wxGetApp().has_current_preset_changes() ||
                        !m_plater->model().objects.empty());*/
    return (m_plater && !m_plater->is_background_process_slicing());
}

bool MainFrame::can_open_project() const
{
    return (m_plater && !m_plater->is_background_process_slicing());
}

bool  MainFrame::can_add_models() const
{
    return (m_plater && !m_plater->is_background_process_slicing() && !m_plater->only_gcode_mode() && !m_plater->using_exported_file());
}

bool MainFrame::can_save() const
{
    return can_save_as() && m_plater->is_project_dirty();
}

bool MainFrame::can_save_as() const
{
    return m_plater && !m_plater->is_background_process_slicing() &&
        !m_plater->get_view3D_canvas3D()->get_gizmos_manager().is_in_editing_mode(false) && !m_plater->using_exported_file() && !m_plater->only_gcode_mode();
}

void MainFrame::save_project()
{
    save_project_as(m_plater->get_project_filename(".3mf"));
}

bool MainFrame::save_project_as(const wxString& filename)
{
    bool ret = (m_plater != nullptr) ? m_plater->export_3mf(into_path(filename)) : false;
    if (ret) {
//        wxGetApp().update_saved_preset_from_current_preset();
        m_plater->reset_project_dirty_after_save();
    }
    return ret;
}

bool MainFrame::can_upload() const
{
    return true;
}

bool MainFrame::can_export_model() const
{
    return (m_plater != nullptr) && !m_plater->model().objects.empty();
}

bool MainFrame::can_export_toolpaths() const
{
    return (m_plater != nullptr) && (m_plater->printer_technology() == ptFFF) && m_plater->is_preview_shown() && m_plater->is_preview_loaded() && m_plater->has_toolpaths_to_export();
}

bool MainFrame::can_export_supports() const
{
    if ((m_plater == nullptr) || (m_plater->printer_technology() != ptSLA) || m_plater->model().objects.empty())
        return false;

    bool can_export = false;
    const PrintObjects& objects = m_plater->sla_print().objects();
    for (const SLAPrintObject* object : objects)
    {
        if (object->has_mesh(slaposPad) || object->has_mesh(slaposSupportTree))
        {
            can_export = true;
            break;
        }
    }
    return can_export;
}

bool MainFrame::can_export_gcode() const
{
    if (m_plater == nullptr)
        return false;

    if (m_plater->only_gcode_mode()) {
        const wxString& gcode_path = m_plater->get_last_loaded_gcode();
        return gcode_path.Find("/calib/xy_offset/") != wxNOT_FOUND ||
               gcode_path.Find("\\calib\\xy_offset\\") != wxNOT_FOUND;
    }

    if (m_plater->model().objects.empty())
        return false;

    if (m_plater->is_export_gcode_scheduled())
        return false;

    // TODO:: add other filters
    PartPlateList &part_plate_list = m_plater->get_partplate_list();
    PartPlate *current_plate = part_plate_list.get_curr_plate();
    if (!current_plate->is_slice_result_ready_for_print())
        return false;

    return true;
}

bool MainFrame::can_export_all_gcode() const
{
    if (m_plater == nullptr)
        return false;

    if (m_plater->model().objects.empty())
        return false;

    if (m_plater->is_export_gcode_scheduled())
        return false;

    // TODO:: add other filters
    PartPlateList& part_plate_list = m_plater->get_partplate_list();
    return part_plate_list.is_all_slice_results_ready_for_print();
}

bool MainFrame::can_print_3mf() const
{
    if (m_plater && !m_plater->model().objects.empty()) {
        if (wxGetApp().preset_bundle->printers.get_edited_preset().is_custom_defined())
            return false;
    }
    return true;
}

bool MainFrame::can_send_gcode() const
{
    if (m_plater && !m_plater->model().objects.empty())
    {
        auto cfg = wxGetApp().preset_bundle->printers.get_edited_preset().config;
        if (const auto *print_host_opt = cfg.option<ConfigOptionString>("print_host"); print_host_opt)
            return !print_host_opt->value.empty();
    }
    return true;
}

/*bool MainFrame::can_export_gcode_sd() const
{
    if (m_plater == nullptr)
        return false;

    if (m_plater->model().objects.empty())
        return false;

    if (m_plater->is_export_gcode_scheduled())
        return false;

    // TODO:: add other filters

    return wxGetApp().removable_drive_manager()->status().has_removable_drives;
}

bool MainFrame::can_eject() const
{
	return wxGetApp().removable_drive_manager()->status().has_eject;
}*/

bool MainFrame::can_slice() const
{
#ifdef SUPPORT_BACKGROUND_PROCESSING
    bool bg_proc = wxGetApp().app_config->get("background_processing") == "1";
    return (m_plater != nullptr) ? !m_plater->model().objects.empty() && !bg_proc : false;
#else
    return (m_plater != nullptr) ? !m_plater->model().objects.empty() : false;
#endif
}

bool MainFrame::can_change_view() const
{
    switch (m_layout)
    {
    default:                   { return false; }
    //BBS GUI refactor: remove unused layout new/dlg
    case ESettingsLayout::Old: {
        int page_id = m_tabpanel->GetSelection();
        return page_id != wxNOT_FOUND && dynamic_cast<const Slic3r::GUI::Plater*>(m_tabpanel->GetPage((size_t)page_id)) != nullptr;
    }
    case ESettingsLayout::GCodeViewer: { return true; }
    }
}

bool MainFrame::can_clone() const {
    return can_select() && !m_plater->is_selection_empty();
}

bool MainFrame::can_select() const
{
    return (m_plater != nullptr) && (m_tabpanel->GetSelection() == TabPosition::tp3DEditor) && !m_plater->model().objects.empty();
}

bool MainFrame::can_deselect() const
{
    return (m_plater != nullptr) && (m_tabpanel->GetSelection() == TabPosition::tp3DEditor) && !m_plater->is_selection_empty();
}

bool MainFrame::can_delete() const
{
    return (m_plater != nullptr) && (m_tabpanel->GetSelection() == TabPosition::tp3DEditor) && !m_plater->is_selection_empty();
}

bool MainFrame::can_delete_all() const
{
    return (m_plater != nullptr) && (m_tabpanel->GetSelection() == TabPosition::tp3DEditor) && !m_plater->model().objects.empty();
}

bool MainFrame::can_reslice() const
{
    return (m_plater != nullptr) && !m_plater->model().objects.empty();
}

static const char* double_wall_slicing_validation_message(Plater* plater);

void MainFrame::slice_plate(SliceSelectType type)
{
    if (double_wall_slicing_validation_message(m_plater)) {
        m_plater->schedule_background_process();
        return;
    }
    if (has_filament_nozzle_error(type)) {
        Test::EVENT_SPREAD("slice_all_completed", "failed:filament_nozzle_mapping");
        return;
    }
    if (type != SliceSelectType::eSliceAll && !get_enable_slice_status(false))
        return;
    if (type == SliceSelectType::eSliceAll && m_plater->only_gcode_mode()) {
        Test::EVENT_SPREAD("slice_all_completed", "failed:only_gcode_mode");
        return;
    }

    // Preserve the complete click, before mapping, Model update or tab changes.
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_slice_action result=requested slice_type=" << static_cast<unsigned>(type)
            << " project_id=" << m_plater->model().id().id
            << " snapshot_time=" << m_plater->get_active_snapshot_time();
    });
    if (m_plater->defer_gizmo_action([this, type] {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_slice_action result=resumed slice_type=" << static_cast<unsigned>(type)
                    << " project_id=" << m_plater->model().id().id;
            });
            slice_plate(type);
        })) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_slice_action result=deferred slice_type=" << static_cast<unsigned>(type)
                << " project_id=" << m_plater->model().id().id;
        });
        return;
    }

    // A manual grouping must complete before update() can start slicing.
    if (!m_plater->sidebar().prepare_filament_nozzle_mapping_for_slice(
            true, type == SliceSelectType::eSliceAll)) {
        Test::EVENT_SPREAD("slice_all_completed", "failed:filament_nozzle_mapping");
        return;
    }

    // this->m_plater->select_view_3D("Preview");
    m_plater->exit_gizmo();
    m_plater->update(true, true);

	wxGetApp().check_user_lite_mode_dlg();

    if (type == SliceSelectType::eSliceAll)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_SLICE_ALL));
    else
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_SLICE_PLATE));
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_slice_action result=event_dispatched slice_type=" << static_cast<unsigned>(type)
            << " project_id=" << m_plater->model().id().id;
    });
    // The queued slice event owns grouping and slicing for this request.
    // Do not also enqueue the Preview tab's automatic slicing callback.
    const bool tab_event_enabled = m_tab_event_enabled;
    m_tab_event_enabled = false;
    this->m_tabpanel->SetSelection(tpPreview);
    m_tab_event_enabled = tab_event_enabled;
    this->m_topbar->SetSelection(tpPreview);
}

void MainFrame::print_plate(PrintSelectType tp){
    if (tp == eUpload3mf)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_UPLOAD_3MF));

    m_print_select = tp;
    if (!get_enable_print_status(false))
        return;

    if (wxGetApp().preset_bundle->machine_is_belt()) {
        m_plater->restore_belt_trans();
    }

    if (!m_plater->apply_background_progress())
        return;
        
    if (m_print_select == ePrintAll)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_PRINT_ALL));
    else if (m_print_select == ePrintPlate)
    {
        PresetBundle& preset_bundle = *wxGetApp().preset_bundle;
        bool is_cx_vendor = preset_bundle.is_cx_vendor();
        if(is_cx_vendor){
            this->select_tab((int)MainFrame::tpDeviceMgr);
        }
        else
        {
            wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_PRINT_PLATE));
        }
    }
    else if(m_print_select == ePrintMultiMachine)
            wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_PRINT_MULTI_MACHINE));
    else if (m_print_select == eExportGcode)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_EXPORT_GCODE));
    else if (m_print_select == eSendGcode)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_SEND_GCODE));
    else if (m_print_select == eUploadGcode)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_UPLOAD_GCODE));
    else if (m_print_select == eExportSlicedFile)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_EXPORT_SLICED_FILE));
    else if (m_print_select == eExportAllSlicedFile)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_EXPORT_ALL_SLICED_FILE));
    else if (m_print_select == eSendToPrinter)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_SEND_TO_PRINTER));
    else if (m_print_select == eSendToPrinterAll)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_SEND_TO_PRINTER_ALL));
    else if (m_print_select == eSendToLocalNetPrinter)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_SEND_TO_LOCAL_NET_PRINTER));
    else if (m_print_select == eSendToMultLocalNetPrinter)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_PRINT_MULTI_MACHINE));
    else if (m_print_select == eSendToFluiddPrinter)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_FLUIDD_PRINT_MACHINE));
    
   /* else if (m_print_select == eUpload3mf)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_UPLOAD_3MF));*/
}

wxBoxSizer* MainFrame::create_side_tools()
{
    enable_multi_machine = wxGetApp().is_enable_multi_machine();
    int em = em_unit();
    wxBoxSizer* sizer = new wxBoxSizer(wxHORIZONTAL);

    m_slice_select = eSlicePlate;
    m_print_select = eSendToLocalNetPrinter;

    // m_publish_btn = new Button(this, _L("Upload"), "bar_publish", 0, FromDIP(16));
    m_slice_btn = new SideButton(this, _L("Slice plate"), "");
    // Creality:for slice aotomation in test_framework
    constexpr wxWindowID slice_btn_id_for_automation = Test::toWxWinId(Test::Button::Slice);
    m_slice_btn->SetId(slice_btn_id_for_automation);

    m_slice_option_btn = new SideButton(this, "", "sidebutton_dropdown", 0, FromDIP(14));
    m_print_btn = new SideButton(this, _L("Print plate"), "");
    m_print_option_btn = new SideButton(this, "", "sidebutton_dropdown", 0, FromDIP(14));

    update_side_button_style();
    // m_publish_btn->Hide();
    m_slice_option_btn->Enable();
    m_print_option_btn->Enable();
    // sizer->Add(m_publish_btn, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, FromDIP(1));
    // sizer->Add(FromDIP(15), 0, 0, 0, 0);
    sizer->Add(m_slice_option_btn, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(1));
    sizer->Add(m_slice_btn, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, FromDIP(1));
    sizer->Add(FromDIP(15), 0, 0, 0, 0);
    sizer->Add(m_print_option_btn, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(1));
    sizer->Add(m_print_btn, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, FromDIP(1));
    sizer->Add(FromDIP(19), 0, 0, 0, 0);

    sizer->Layout();

    m_slice_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        slice_plate(static_cast<SliceSelectType>(m_slice_select));
    });

    m_print_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent& event)
        {
            //this->m_plater->select_view_3D("Preview");
            if (m_print_select == ePrintAll || m_print_select == ePrintPlate || m_print_select == ePrintMultiMachine)
            {
                if (!m_plater->apply_background_progress())
                    return;
                // check valid of print
                m_print_enable = get_enable_print_status();
                m_print_btn->Enable(m_print_enable);
                if (m_print_enable) {
                    if (m_print_select == ePrintAll)
                        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_PRINT_ALL));
                    if (m_print_select == ePrintPlate)
                        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_PRINT_PLATE));
                    if(m_print_select == ePrintMultiMachine)
                         wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_PRINT_MULTI_MACHINE));
                }
            }
            else if (m_print_select == eExportGcode)
                wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_EXPORT_GCODE));
            else if (m_print_select == eSendGcode)
                wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_SEND_GCODE));
            else if (m_print_select == eUploadGcode)
                wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_UPLOAD_GCODE));
            else if (m_print_select == eExportSlicedFile)
                print_plate(eExportSlicedFile);
            else if (m_print_select == eExportAllSlicedFile)
                print_plate(eExportAllSlicedFile);
            else if (m_print_select == eSendToPrinter)
                wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_SEND_TO_PRINTER));
            else if (m_print_select == eSendToPrinterAll)
                wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_SEND_TO_PRINTER_ALL));
            /* else if (m_print_select == ePrintMultiMachine)
                 wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_PRINT_MULTI_MACHINE));*/
        });

    m_slice_option_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent& event)
        {
            SidePopup* p = new SidePopup(this);
            SideButton* slice_all_btn = new SideButton(p, _L("Slice all"), "");
            slice_all_btn->SetCornerRadius(0);
            SideButton* slice_plate_btn = new SideButton(p, _L("Slice plate"), "");
            slice_plate_btn->SetCornerRadius(0);

            slice_all_btn->Bind(wxEVT_BUTTON, [this, p](wxCommandEvent&) {
                m_slice_btn->SetLabel(_L("Slice all"));
                m_slice_select = eSliceAll;
                m_slice_enable = get_enable_slice_status(false);
                refresh_slice_button();
                this->Layout();
                p->Dismiss();
                });

            slice_plate_btn->Bind(wxEVT_BUTTON, [this, p](wxCommandEvent&) {
                m_slice_btn->SetLabel(_L("Slice plate"));
                m_slice_select = eSlicePlate;
                m_slice_enable = get_enable_slice_status(false);
                refresh_slice_button();
                this->Layout();
                p->Dismiss();
                });
            p->append_button(slice_all_btn);
            p->append_button(slice_plate_btn);
            p->Popup(m_slice_btn);
        }
    );

    m_print_option_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent& event)
        {
            SidePopup* p = new SidePopup(this);

            if (wxGetApp().preset_bundle
                && !wxGetApp().preset_bundle->is_bbl_vendor()) {
                // ThirdParty Buttons
                SideButton* export_gcode_btn = new SideButton(p, _L("Export G-code file"), "");
                export_gcode_btn->SetCornerRadius(0);
                export_gcode_btn->Bind(wxEVT_BUTTON, [this, p](wxCommandEvent&) {
                    m_print_btn->SetLabel(_L("Export G-code file"));
                    m_print_select = eExportGcode;
                    m_print_enable = get_enable_print_status();
                    m_print_btn->Enable(m_print_enable);
                    this->Layout();
                    p->Dismiss();
                    });

                // upload and print
                SideButton* send_gcode_btn = new SideButton(p, _L("Print"), "");
                send_gcode_btn->SetCornerRadius(0);
                send_gcode_btn->Bind(wxEVT_BUTTON, [this, p](wxCommandEvent&) {
                    m_print_btn->SetLabel(_L("Print"));
                    m_print_select = eSendGcode;
                    m_print_enable = get_enable_print_status();
                    m_print_btn->Enable(m_print_enable);
                    this->Layout();
                    p->Dismiss();
                    });

                p->append_button(send_gcode_btn);
                p->append_button(export_gcode_btn);
            }
            else {
                //Creality Print Buttons
                SideButton* print_plate_btn = new SideButton(p, _L("Print plate"), "");
                print_plate_btn->SetCornerRadius(0);

                SideButton* send_to_printer_btn = new SideButton(p, _L("Send"), "");
                send_to_printer_btn->SetCornerRadius(0);

                SideButton* export_sliced_file_btn = new SideButton(p,/* _L("Export plate sliced file"),*/ _L("Export G-code"), "");
                export_sliced_file_btn->SetCornerRadius(0);

                SideButton* export_all_sliced_file_btn = new SideButton(p, _L("Export all sliced file"), "");
                export_all_sliced_file_btn->SetCornerRadius(0);

                print_plate_btn->Bind(wxEVT_BUTTON, [this, p](wxCommandEvent&) {
                    m_print_btn->SetLabel(_L("Print plate"));
                    m_print_select = ePrintPlate;
                    m_print_enable = get_enable_print_status();
                    m_print_btn->Enable(m_print_enable);
                    this->Layout();
                    p->Dismiss();
                    });

                SideButton* print_all_btn = new SideButton(p, _L("Print all"), "");
                print_all_btn->SetCornerRadius(0);
                print_all_btn->Bind(wxEVT_BUTTON, [this, p](wxCommandEvent&) {
                    m_print_btn->SetLabel(_L("Print all"));
                    m_print_select = ePrintAll;
                    m_print_enable = get_enable_print_status();
                    m_print_btn->Enable(m_print_enable);
                    this->Layout();
                    p->Dismiss();
                    });

                send_to_printer_btn->Bind(wxEVT_BUTTON, [this, p](wxCommandEvent&) {
                    m_print_btn->SetLabel(_L("Send"));
                    m_print_select = eSendToPrinter;
                    m_print_enable = get_enable_print_status();
                    m_print_btn->Enable(m_print_enable);
                    this->Layout();
                    p->Dismiss();
                    });

                SideButton* send_to_printer_all_btn = new SideButton(p, _L("Send all"), "");
                send_to_printer_all_btn->SetCornerRadius(0);
                send_to_printer_all_btn->Bind(wxEVT_BUTTON, [this, p](wxCommandEvent&) {
                    m_print_btn->SetLabel(_L("Send all"));
                    m_print_select = eSendToPrinterAll;
                    m_print_enable = get_enable_print_status();
                    m_print_btn->Enable(m_print_enable);
                    this->Layout();
                    p->Dismiss();
                    });

                // Creality:for slice aotomation in test_framework
                constexpr wxWindowID export_gcode_btn_id_for_automation = Test::toWxWinId(Test::Button::ExportGCode);
                export_sliced_file_btn->SetId(export_gcode_btn_id_for_automation);
                export_sliced_file_btn->Bind(wxEVT_BUTTON, [this, p](wxCommandEvent&) {
                    m_print_btn->SetLabel(/*_L("Export plate sliced file")*/ _L("Export G-code"));
                    m_print_select = eExportSlicedFile;
                    m_print_enable = get_enable_print_status();
                    m_print_btn->Enable(m_print_enable);
                    this->Layout();
                    p->Dismiss();
                    });

                export_all_sliced_file_btn->Bind(wxEVT_BUTTON, [this, p](wxCommandEvent&) {
                    m_print_btn->SetLabel(_L("Export all sliced file"));
                    m_print_select = eExportAllSlicedFile;
                    m_print_enable = get_enable_print_status();
                    m_print_btn->Enable(m_print_enable);
                    this->Layout();
                    p->Dismiss();
                    });

                bool support_send = true;
                bool support_print_all = true;

                const auto preset_bundle = wxGetApp().preset_bundle;
                if (preset_bundle) {
                    if (preset_bundle->use_bbl_network()) {
                        // BBL network support everything
                    } else {
                        support_send = false; // All 3rd print hosts do not have the send options

                        auto cfg = preset_bundle->printers.get_edited_preset().config;
                        const auto host_type = cfg.option<ConfigOptionEnum<PrintHostType>>("host_type")->value;

                        // Only simply print support uploading all plates
                        support_print_all = host_type == PrintHostType::htSimplyPrint;
                    }
                }

                p->append_button(print_plate_btn);
                if (support_print_all) {
                    p->append_button(print_all_btn);
                }
                if (support_send) {
                    p->append_button(send_to_printer_btn);
                    p->append_button(send_to_printer_all_btn);
                }
                if (enable_multi_machine) {
                    SideButton* print_multi_machine_btn = new SideButton(p, _L("Send to Multi-device"), "");
                    print_multi_machine_btn->SetCornerRadius(0);
                    print_multi_machine_btn->Bind(wxEVT_BUTTON, [this, p](wxCommandEvent&) {
                        m_print_btn->SetLabel(_L("Send to Multi-device"));
                        m_print_select = ePrintMultiMachine;
                        m_print_enable = get_enable_print_status();
                        m_print_btn->Enable(m_print_enable);
                        this->Layout();
                        p->Dismiss();
                    });
                    p->append_button(print_multi_machine_btn);
                }
                p->append_button(export_sliced_file_btn);
                p->append_button(export_all_sliced_file_btn);
                SideButton* export_gcode_btn = new SideButton(p, _L("Export G-code file"), "");
                export_gcode_btn->SetCornerRadius(0);
                export_gcode_btn->Bind(wxEVT_BUTTON, [this, p](wxCommandEvent&) {
                    m_print_btn->SetLabel(_L("Export G-code file"));
                    m_print_select = eExportGcode;
                    m_print_enable = get_enable_print_status();
                    m_print_btn->Enable(m_print_enable);
                    this->Layout();
                    p->Dismiss();
                });
                p->append_button(export_gcode_btn);
            }

            p->Popup(m_print_btn);
        }
    );

    /*
    Button * aux_btn = new Button(this, _L("Auxiliary"));
    aux_btn->SetBackgroundColour(0x3B4446);
    aux_btn->Bind(wxEVT_BUTTON, [](auto e) {
        wxGetApp().sidebar().show_auxiliary_dialog();
    });
    sizer->Add(aux_btn, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, 1 * em / 10);
    */
    sizer->Add(FromDIP(19), 0, 0, 0, 0);

    return sizer;
}

static const char* double_wall_slicing_validation_message(Plater* plater)
{
    const auto* bundle = wxGetApp().preset_bundle;
    if (plater == nullptr || bundle == nullptr || plater->only_gcode_mode() || plater->using_exported_file() ||
        bundle->printers.get_edited_preset().printer_technology() != ptFFF)
        return nullptr;

    const auto& config = bundle->prints.get_edited_preset().config;
    const auto* wall_loops = config.option<ConfigOptionInt>("wall_loops");
    if (wall_loops != nullptr && requires_double_wall_wall_loops(
            wall_loops->value, bundle->filament_presets.size(), bundle->mixed_filaments))
        return kDoubleWallWallLoopsValidationMessage;

    if (config.has("wall_generator") && requires_double_wall_classic_generator(
            config.opt_enum<PerimeterGeneratorType>("wall_generator"), bundle->filament_presets.size(), bundle->mixed_filaments))
        return kDoubleWallWallGeneratorValidationMessage;

    // Only the active plate has current local-override validation results.
    const PartPlate* current_plate = plater->get_partplate_list().get_curr_plate();
    if (current_plate == nullptr)
        return nullptr;
    const std::string& error = current_plate->get_validate_error_message();
    for (const char* message : {kDoubleWallWallLoopsValidationMessage, kDoubleWallWallGeneratorValidationMessage})
        if (error == message || error == _u8L(message))
            return message;
    return nullptr;
}

bool MainFrame::has_filament_nozzle_error(SliceSelectType type) const
{
    return type == eSliceAll ? m_all_plates_filament_nozzle_error : m_current_plate_filament_nozzle_error;
}

void MainFrame::set_filament_nozzle_errors(bool current_plate, bool all_plates)
{
    if (m_current_plate_filament_nozzle_error == current_plate && m_all_plates_filament_nozzle_error == all_plates)
        return;

    m_current_plate_filament_nozzle_error = current_plate;
    m_all_plates_filament_nozzle_error = all_plates;
    refresh_slice_button();

    if (m_plater != nullptr)
        if (auto *canvas = m_plater->get_current_canvas3D()) {
            canvas->set_as_dirty();
            canvas->request_extra_frames(1);
        }
}

void MainFrame::refresh_slice_button()
{
    if (m_slice_btn != nullptr)
        m_slice_btn->Enable(m_slice_enable && !has_filament_nozzle_error(static_cast<SliceSelectType>(m_slice_select)));
    if (m_slice_option_btn != nullptr)
        m_slice_option_btn->Enable(!m_current_plate_filament_nozzle_error || !m_all_plates_filament_nozzle_error);
}

bool MainFrame::get_enable_slice_status(bool check_filament_nozzles)
{
    if (check_filament_nozzles && has_filament_nozzle_error(static_cast<SliceSelectType>(m_slice_select)))
        return false;

    bool enable = true;

    bool on_slicing = m_plater->is_background_process_slicing();
    if (on_slicing) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": on slicing, return false directly!");
        return false;
    }
    else if  (m_plater->only_gcode_mode() || m_plater->using_exported_file()) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": in gcode/exported 3mf mode, return false directly!");
        return false;
    }

    PartPlateList &part_plate_list = m_plater->get_partplate_list();
    PartPlate *current_plate = part_plate_list.get_curr_plate();

    if (double_wall_slicing_validation_message(m_plater))
        return false;

    if (m_slice_select == eSliceAll)
    {
        /*if (part_plate_list.is_all_slice_results_valid())
        {
            enable = false;
        }
        else if (!part_plate_list.is_all_plates_ready_for_slice())
        {
            enable = false;
        }*/
        //always enable slice_all button
        enable = true;
    }
    else if (m_slice_select == eSlicePlate)
    {
        if (current_plate->is_slice_result_valid())
        {
            enable = false;
        }
        else if (!current_plate->can_slice())
        {
            enable = false;
        }
    }

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": m_slice_select %1%, enable= %2% ")%m_slice_select %enable;
    return enable;
}

bool MainFrame::get_enable_print_status(bool is_all_or_any_of_them)
{
    return get_enable_print_status(static_cast<PrintSelectType>(m_print_select), is_all_or_any_of_them);
}

bool MainFrame::get_enable_print_status(PrintSelectType action, bool is_all_or_any_of_them)
{
    bool enable = true;

    PartPlateList &part_plate_list = m_plater->get_partplate_list();
    PartPlate *current_plate = part_plate_list.get_curr_plate();
    bool is_all_plates = wxGetApp().plater()->get_preview_canvas3D()->is_all_plates_selected();

    if (action == ePrintAll)
    {
        if (!part_plate_list.is_all_slice_results_ready_for_print())
        {
            enable = false;
        }
    }
    else if (action == ePrintPlate)
    {
        if (current_plate->has_tower_overlap() ||
            (!current_plate->is_slice_result_ready_for_print() && current_plate->get_slice_result()->filename.empty()))
        {
            enable = false;
        }
        enable = enable && !is_all_plates;
    }
    else if (action == eExportGcode)
    {
        if (wxGetApp().plater()->only_gcode_mode()) {
            const wxString& gcode_path = m_plater->get_last_loaded_gcode();
            enable = gcode_path.Find("/calib/xy_offset/") != wxNOT_FOUND ||
                     gcode_path.Find("\\calib\\xy_offset\\") != wxNOT_FOUND;
        } else if (!current_plate->is_slice_result_ready_for_print()) {
            enable = false;
        }
        enable = enable && !is_all_plates;
    }
    else if (action == eSendGcode)
    {
        if (!current_plate->is_slice_result_valid() || current_plate->has_tower_overlap())
            enable = false;
        if (!can_send_gcode())
            enable = false;
        enable = enable && !is_all_plates;
    }
    //else if (action == eUploadGcode) {
    //    if (wxGetApp().plater()->only_gcode_mode()) {
    //        enable = true;
    //    } else if (!current_plate->is_slice_result_valid())
    //        enable = false;
    //    /*f (!can_send_gcode())
    //        enable = false;*/
    //    enable = enable && !is_all_plates;
    //}
    else if (action == eExportSlicedFile)
    {
        if (wxGetApp().plater()->only_gcode_mode()) {
            const wxString& gcode_path = m_plater->get_last_loaded_gcode();
            enable = gcode_path.Find("/calib/xy_offset/") != wxNOT_FOUND ||
                     gcode_path.Find("\\calib\\xy_offset\\") != wxNOT_FOUND;
        } else if (!current_plate->is_slice_result_ready_for_export()) {
            enable = false;
        }
        enable = enable && !is_all_plates;
	}
	else if (action == eSendToPrinter)
	{
        if (wxGetApp().plater()->only_gcode_mode()) {
            enable = true;
        }
		else if (!current_plate->is_slice_result_ready_for_print())
		{
			enable = false;
		}
        enable = enable && !is_all_plates;
	}
    else if (action == eSendToLocalNetPrinter || action == eUploadGcode || action ==eSendToMultLocalNetPrinter || action == eSendToFluiddPrinter)
    {
        if (wxGetApp().plater()->only_gcode_mode())
        {
            if(current_plate->get_slice_result() && current_plate->get_slice_result()->filename!="")
                enable = true;
            else
                enable = false;
        }
        else if (!current_plate->is_slice_result_ready_for_print())
        {
            enable = false;
        }

        if(enable && is_all_plates)
        {
            PartPlate* firstPartPlate = part_plate_list.get_plate(0);
            if(firstPartPlate)
            {
                if(!firstPartPlate->is_slice_result_ready_for_print())
                {
                    enable = false;
                }
            }
            else
            {
                enable = false;
            }
        }

    }
    else if (action == eSendToPrinterAll)
    {
        if (!part_plate_list.is_all_slice_results_ready_for_print())
        {
            enable = false;
        }
    }
    else if (action == eExportAllSlicedFile)
    {
        if(is_all_or_any_of_them)
        {
            if (!part_plate_list.is_all_slice_result_ready_for_export())
            {
                enable = false;
            }
        }
        else
        {
            if (!part_plate_list.is_all_slice_result_ready_for_export())
            {
                enable = false;
            }
        }

    }
    else if (action == ePrintMultiMachine)
    {
        if (!current_plate->is_slice_result_ready_for_print())
        {
            enable = false;
        }
        enable = enable && !is_all_plates;
    }

    //BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": action %1%, enable= %2% ")%action %enable;

    return enable;
}

void MainFrame::update_side_button_style()
{
    // BBS
    int em = em_unit();

    /*m_slice_btn->SetLayoutStyle(1);
    m_slice_btn->SetTextLayout(SideButton::EHorizontalOrientation::HO_Center, FromDIP(15));
    m_slice_btn->SetMinSize(wxSize(-1, FromDIP(24)));
    m_slice_btn->SetCornerRadius(FromDIP(12));
    m_slice_btn->SetExtraSize(wxSize(FromDIP(38), FromDIP(10)));
    m_slice_btn->SetBottomColour(wxColour(0x3B4446));*/
    StateColor m_btn_bg_enable = StateColor(
        std::pair<wxColour, int>(wxColour(0, 137, 123), StateColor::Pressed), 
        std::pair<wxColour, int>(wxColour(48, 221, 112), StateColor::Hovered),
        std::pair<wxColour, int>(wxColour(0, 150, 136), StateColor::Normal)
    );

    // m_publish_btn->SetMinSize(wxSize(FromDIP(125), FromDIP(24)));
    // m_publish_btn->SetCornerRadius(FromDIP(12));
    // m_publish_btn->SetBackgroundColor(m_btn_bg_enable);
    // m_publish_btn->SetBorderColor(m_btn_bg_enable);
    // m_publish_btn->SetBackgroundColour(wxColour(59,68,70));
    // m_publish_btn->SetTextColor(StateColor::darkModeColorFor("#FFFFFE"));

    m_slice_btn->SetTextLayout(SideButton::EHorizontalOrientation::HO_Left, FromDIP(15));
    m_slice_btn->SetCornerRadius(FromDIP(12));
    m_slice_btn->SetExtraSize(wxSize(FromDIP(38), FromDIP(10)));
    m_slice_btn->SetMinSize(wxSize(-1, FromDIP(24)));

    m_slice_option_btn->SetTextLayout(SideButton::EHorizontalOrientation::HO_Center);
    m_slice_option_btn->SetCornerRadius(FromDIP(12));
    m_slice_option_btn->SetExtraSize(wxSize(FromDIP(10), FromDIP(10)));
    m_slice_option_btn->SetIconOffset(FromDIP(2));
    m_slice_option_btn->SetMinSize(wxSize(FromDIP(24), FromDIP(24)));

    m_print_btn->SetTextLayout(SideButton::EHorizontalOrientation::HO_Left, FromDIP(15));
    m_print_btn->SetCornerRadius(FromDIP(12));
    m_print_btn->SetExtraSize(wxSize(FromDIP(38), FromDIP(10)));
    m_print_btn->SetMinSize(wxSize(-1, FromDIP(24)));

    m_print_option_btn->SetTextLayout(SideButton::EHorizontalOrientation::HO_Center);
    m_print_option_btn->SetCornerRadius(FromDIP(12));
    m_print_option_btn->SetExtraSize(wxSize(FromDIP(10), FromDIP(10)));
    m_print_option_btn->SetIconOffset(FromDIP(2));
    m_print_option_btn->SetMinSize(wxSize(FromDIP(24), FromDIP(24)));
}

void MainFrame::update_slice_print_status(SlicePrintEventType event, bool can_slice, bool can_print)
{
    bool enable_print = true, enable_slice = true;


    if (!can_slice)
    {
        if (m_slice_select == eSlicePlate)
            enable_slice = false;
    }
    if (!can_print)
        enable_print = false;


    //process print logic
    if (enable_print)
    {
        enable_print = get_enable_print_status();
    }

    //process slice logic
    if (enable_slice)
    {
        enable_slice = get_enable_slice_status(false);
    }

    const char* double_wall_error = double_wall_slicing_validation_message(m_plater);
    if (double_wall_error != nullptr)
        enable_slice = false;
    for (SideButton* button : {m_slice_btn, m_slice_option_btn}) {
        if (button == nullptr)
            continue;
        if (double_wall_error != nullptr)
            button->SetToolTip(_L(double_wall_error));
        else if (const wxToolTip* tooltip = button->GetToolTip(); tooltip != nullptr &&
                 (tooltip->GetTip() == _L(kDoubleWallWallLoopsValidationMessage) ||
                  tooltip->GetTip() == _L(kDoubleWallWallGeneratorValidationMessage)))
            button->UnsetToolTip();
    }

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" m_slice_select %1%: can_slice= %2%, can_print %3%, enable_slice %4%, enable_print %5% ")%m_slice_select % can_slice %can_print %enable_slice %enable_print;
    m_print_btn->Enable(enable_print);
    m_slice_enable = enable_slice;
    refresh_slice_button();
    m_print_enable = enable_print;
    topbar()->EnableUpload3mf();
   
}


wxSize MainFrame::GetMinimumWindowSize() const
{
    // While minimized, wxMSW GetSize() returns the restore rectangle but
    // GetClientSize() returns the minimized client area. ClientToWindowSize()
    // would treat their difference as a border and inflate the minimum on
    // every restore, including queries from WM_GETMINMAXINFO.
    if (IsIconized())
        return GetMinSize();

    wxSize minimum = wxGetApp().get_min_size_ex(const_cast<MainFrame*>(this));
    if (!m_topbar)
        return minimum;

    const int border_width = ClientToWindowSize(wxSize(0, 0)).GetWidth();
    const int display_index = wxDisplay::GetFromWindow(this);
    const int work_width = display_index == wxNOT_FOUND
        ? minimum.x : wxDisplay(display_index).GetClientArea().GetWidth();
    const int toolbar_width = m_topbar->GetMinSize().x;
    minimum.x = std::max(std::min(minimum.x, work_width), toolbar_width + border_width);
    return minimum;
}

void MainFrame::UpdateMinimumWindowSize()
{
    // Preserve the last valid size hints until the window is restored.
    if (IsIconized())
        return;

    const wxSize minimum = GetMinimumWindowSize();
#ifndef __APPLE__
    if (GetMinSize() != minimum)
        SetMinSize(minimum);
#endif
    if (!IsMaximized() && !IsIconized()) {
        const wxSize current = GetSize();
        const wxSize adjusted(std::max(current.x, minimum.x), std::max(current.y, minimum.y));
        if (adjusted != current)
            SetSize(adjusted);
    }
}

void MainFrame::on_dpi_changed(const wxRect& suggested_rect)
{
    wxGetApp().update_fonts(this);
    this->SetFont(this->normal_font());

#ifdef _MSW_DARK_MODE
    // update common mode sizer
    if (!wxGetApp().tabs_as_menu())
        dynamic_cast<Notebook*>(m_tabpanel)->Rescale();
#endif

#ifndef __APPLE__
    // BBS
    m_topbar->Rescale(true);
#endif

    m_tabpanel->Rescale();

    update_side_button_style();

    m_slice_btn->Rescale();
    m_print_btn->Rescale();
    m_slice_option_btn->Rescale();
    m_print_option_btn->Rescale();

    // update Plater
    wxGetApp().plater()->msw_rescale();

    // update Tabs
    //BBS GUI refactor: remove unused layout new/dlg
    //if (m_layout != ESettingsLayout::Dlg) // Do not update tabs if the Settings are in the separated dialog
    m_param_panel->msw_rescale();
    //m_project->msw_rescale();
    //if(m_monitor)
    //    m_monitor->msw_rescale();
    //if(m_multi_machine)
    //    m_multi_machine->msw_rescale();
    //if(m_calibration)
    //    m_calibration->msw_rescale();

    // BBS
#if 0
    for (size_t id = 0; id < m_menubar->GetMenuCount(); id++)
        msw_rescale_menu(m_menubar->GetMenu(id));
#endif

    // Refresh the native minimum tracking size for the new monitor DPI without
    // discarding the user's restored window size.
    UpdateMinimumWindowSize();

    Layout();
    Refresh();
}

void MainFrame::on_sys_color_changed()
{
    // Moving a window between displays may synchronously emit this event while
    // MainFrame and the OpenGL canvases are still being constructed.
    if (!wxGetApp().initialized())
        return;

    wxBusyCursor wait;
    wxWindowUpdateLocker no_updates(this);

    // update label colors in respect to the system mode
    wxGetApp().init_label_colours();

#ifndef __WINDOWS__
    wxGetApp().force_colors_update();
    wxGetApp().update_ui_from_settings();
#endif //__APPLE__

#ifdef __WXMSW__
    wxGetApp().UpdateDarkUI(m_tabpanel);
 //   m_statusbar->update_dark_ui();
#endif

    // BBS
    m_tabpanel->Rescale();
    m_param_panel->sys_color_changed();

    // update Plater
    m_plater->sys_color_changed();
#ifdef __WXMSW__
    SetBackgroundColour(m_plater->GetBackgroundColour());
#endif
    //if(m_monitor)
    //    m_monitor->on_sys_color_changed();
    //if(m_calibration)
    //    m_calibration->on_sys_color_changed();
    // update Tabs
    for (auto tab : wxGetApp().tabs_list)
        tab->sys_color_changed();
    for (auto tab : wxGetApp().model_tabs_list)
        tab->sys_color_changed();
    wxGetApp().plate_tab->sys_color_changed();

    MenuFactory::sys_color_changed(m_menubar);

    m_topbar->Rescale(false);
    wxGetApp().UpdateDarkUI(m_topbar);
    this->Refresh();

    m_sidebar_theme_repaint_pending = true;

    // Defer WebView reload and device-manager theme notifications so native UI repaints immediately.
    CallAfter([this]() {
        if (IsBeingDeleted())
            return;
#if CUSTOM_COMMUNITY_ENABLE
        if (m_webview && m_webview->Browse()) {
            const bool dark = Slic3r::GUI::wxGetApp().dark_mode();
            m_webview->Browse()->SetUserAgent(wxString::Format("Creality-Slicer/v%s (%s) Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko)", SLIC3R_VERSION,
                    dark ? "dark" : "light"));
            m_webview->Browse()->Reload();
        }
#endif
        DM::AppMgr::Ins().SystemThemeChanged();
    });
}

void MainFrame::repaint_sidebar_after_theme_change()
{
    // Preferences runs a nested event loop with the main frame disabled.
    // Keep the repaint pending until it closes and the controls can draw their enabled state.
    if (!m_sidebar_theme_repaint_pending || !IsEnabled())
        return;
    m_sidebar_theme_repaint_pending = false;
    if (!m_plater || IsBeingDeleted() || !m_plater->sidebar().IsShownOnScreen())
        return;

    const auto repaint = [](const auto& visit, wxWindow& window) -> void {
        if (!window.IsShown() || window.IsBeingDeleted())
            return;
        window.Refresh(false);
        for (wxWindow* child : window.GetChildren())
            visit(visit, *child);
    };
    repaint(repaint, m_plater->sidebar());
}

#ifdef _MSC_VER
    // \xA0 is a non-breaking space. It is entered here to spoil the automatic accelerators,
    // as the simple numeric accelerators spoil all numeric data entry.
static const wxString sep = "\t\xA0";
static const wxString sep_space = "\xA0";
#else
static const wxString sep = " - ";
static const wxString sep_space = "";
#endif

static wxMenu* generate_help_menu(MainFrame* mainframe)
{
    wxMenu* helpMenu = new wxMenu();

    // shortcut key
    append_menu_item(helpMenu, wxID_ANY, _L("Keyboard Shortcuts") + "\tShift+Alt+?", _L("Show the list of the keyboard shortcuts"),
        [](wxCommandEvent&) { wxGetApp().keyboard_shortcuts(); });
    // Show Beginner's Tutorial
    
    // append_menu_item(helpMenu, wxID_ANY, _L("Setup Wizard"), _L("Setup Wizard"), [](wxCommandEvent &) {wxGetApp().ShowUserGuide();});

    helpMenu->AppendSeparator();
    // Open Config Folder
    append_menu_item(helpMenu, wxID_ANY, _L("Show Configuration Folder"), _L("Show Configuration Folder"),
        [](wxCommandEvent&) { Slic3r::GUI::desktop_open_datadir_folder(); });

    // append_menu_item(helpMenu, wxID_ANY, _L("Show Tip of the Day"), _L("Show Tip of the Day"), [](wxCommandEvent&) {
    //     wxGetApp().plater()->get_dailytips()->open();
    //     wxGetApp().plater()->get_current_canvas3D()->set_as_dirty();
    //     });

    // Report a bug
    //append_menu_item(helpMenu, wxID_ANY, _L("Report Bug(TODO)"), _L("Report a bug of CrealityPrint"),
    //    [](wxCommandEvent&) {
    //        //TODO
    //    });
#if !defined(CUSTOMIZED) || defined(CUSTOM_CHECKUPDATE_ENABLED)
    // Check New Version
    append_menu_item(helpMenu, wxID_ANY, _L("Check for Update"), _L("Check for Update"),
        [](wxCommandEvent&) {

            wxGetApp().check_new_version_cx(true, 1);

        }, "", nullptr, []() {
            return true;
        });

    if (wxGetApp().is_editor())
        append_menu_item(helpMenu, wxID_ANY, _L("Check for Preset Updates"), _L("Check for Preset Updates"),
            [](wxCommandEvent &) { UpdateParams::getInstance().checkParamsNeedUpdate(true); });

    // -- hide the network test
    //append_menu_item(helpMenu, wxID_ANY, _L("Open Network Test"), _L("Open Network Test"), [](wxCommandEvent&) {
    //        NetworkTestDialog dlg(wxGetApp().mainframe);
    //        dlg.ShowModal();
    //    });

    helpMenu->AppendSeparator();
#endif

    // use course
    append_menu_item(helpMenu, wxID_ANY, _L("Use Course"), _L("Use Course"), [](wxCommandEvent&) {
            std::string url = "https://wiki.creality.com/en/software/update-released";
            // if (const std::string country_code = wxGetApp().app_config->get_country_code(); country_code == "CN") {
            //     url = "https://wiki.creality.com/zh/software/update-released";
            // }
             if (wxGetApp().app_config->get("language") == "zh_CN"){
                url = "https://wiki.creality.com/zh/software/6-0";
             }
             else {
                 url = "https://wiki.creality.com/en/software/6-0";
             }
            wxLaunchDefaultBrowser(url, wxBROWSER_NEW_WINDOW);
        });

    // About
#ifndef __APPLE__
    #if !defined(CUSTOMIZED) || defined(CUSTOM_ABOUTUS_ENABLED)
        wxString about_title = _L("About Us");
        append_menu_item(helpMenu, wxID_ANY, about_title, about_title,
                [](wxCommandEvent&) { Slic3r::GUI::about(); });
    #endif
#endif
    // Privacy Policy
    append_menu_item(helpMenu, wxID_ANY, _L("Privacy Policy"), _L("Privacy Policy"), [](wxCommandEvent&) {
        const std::string language = wxGetApp().app_config->get("language");
        const bool        is_chinese = language == "zh_CN" || language == "zh_TW";
        const std::string url = is_chinese ? "https://wiki.creality.com/zh/software/6-0/privacy"
                                           : "https://wiki.creality.com/en/software/6-0/privacy";
        wxLaunchDefaultBrowser(url, wxBROWSER_NEW_WINDOW);
    });
#if !defined(CUSTOMIZED) || defined(CUSTOM_FEEDBOOK_ENABLED)
    append_menu_item(helpMenu, wxID_ANY, _L("User Feedback"), _L("User Feedback"), [](wxCommandEvent&) {
        AnalyticsEventPayload payload;
        payload.type = AnalyticsDataEventType::ANALYTICS_GOTO_SUPPORT;
        payload.data["entry"] = "menu";
        AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);
        wxLaunchDefaultBrowser(user_feedback_website(), wxBROWSER_NEW_WINDOW);
    });
#endif
    append_menu_item(helpMenu, wxID_ANY, _L("Log View"), _L("Log View"), [](wxCommandEvent&) {
        auto LogFilePath = (boost::filesystem::path(Slic3r::data_dir()) / "log").make_preferred().string();
        desktop_open_any_folder(LogFilePath);
    });

    // Dev tool: dump the slicer parameter schema to a JSON file. The output is
    // intended to be committed as CxAgent/sagent/data/config_schema.json so the
    // agent can build its vector index from a static, version-controlled source
    // instead of accepting per-client pushes from each CP user.
    //
    // Gated behind ENABLE_AI_CONFIG_SCHEMA_EXPORT (Technologies.hpp). Default
    // off — flip the macro to 1 locally before compiling when you need to
    // regenerate the committed schema file, then revert before pushing.
#if ENABLE_AI_CONFIG_SCHEMA_EXPORT
    append_menu_item(
        helpMenu, wxID_ANY,
        _L("Export AI Config Schema") + "...",
        _L("Dump the slicer parameter schema to JSON for CxAgent (developer tool)"),
        [mainframe](wxCommandEvent&) {
            wxFileDialog dlg(
                mainframe,
                _L("Save AI config schema as:"),
                wxGetApp().app_config->get_last_dir(),
                "config_schema.json",
                "JSON files (*.json)|*.json",
                wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
            if (dlg.ShowModal() != wxID_OK)
                return;
            const std::string utf8_path = into_u8(dlg.GetPath());
            std::string message;
            const bool ok = Slic3r::GUI::Bridge::SlicerBridge::ExportConfigSchemaToFile(
                utf8_path, &message);
            if (ok) {
                show_dialog_message(
                    wxString::FromUTF8(message),
                    _L("Export AI Config Schema"),
                    wxOK | wxICON_INFORMATION,
                    mainframe);
            } else {
                show_dialog_message(
                    _L("Export failed:") + " " + wxString::FromUTF8(message),
                    _L("Export AI Config Schema"),
                    wxOK | wxICON_ERROR,
                    mainframe);
            }
        });
#endif // ENABLE_AI_CONFIG_SCHEMA_EXPORT

    if (GUI_App::kEnableUserGuideTour) {
#ifdef __APPLE__
        wxPlatformInfo platformInfo;
        int major = platformInfo.GetOSMajorVersion();
        if(major>=15)
        {
            wxMenuItem* ugItem = append_menu_item(helpMenu, wxID_FIND, _L("User Guide"), _L("User Guide"),
                                              [](wxCommandEvent&) {
            wxGetApp().startTour();

            },"",nullptr, [mainframe]() { return mainframe->m_tabpanel->GetSelection() == MainFrame::TabPosition::tp3DEditor;},mainframe);
        }
#elif defined(__linux__) || defined(__LINUX__)
#else
        wxMenuItem* ugItem = append_menu_item(helpMenu, wxID_FIND, _L("User Guide"), _L("User Guide"),
                                              [](wxCommandEvent&) {
            wxGetApp().startTour();

        },"",nullptr, [mainframe]() { return mainframe->m_tabpanel->GetSelection() == MainFrame::TabPosition::tp3DEditor;},mainframe);
#endif
    }
    return helpMenu;
}


static void add_common_publish_menu_items(wxMenu* publish_menu, MainFrame* mainFrame)
{
#ifndef __WINDOWS__
    append_menu_item(publish_menu, wxID_ANY, _L("Upload Models"), _L("Upload Models"),
        [](wxCommandEvent&) {
            if (!wxGetApp().getAgent()) {
                BOOST_LOG_TRIVIAL(info) << "publish: no agent";
                return;
            }

            json j;
            NetworkAgent* agent = GUI::wxGetApp().getAgent();

            //if (GUI::wxGetApp().plater()->model().objects.empty()) return;
            wxGetApp().open_publish_page_dialog();
        });

    append_menu_item(publish_menu, wxID_ANY, _L("Download Models"), _L("Download Models"),
        [](wxCommandEvent&) {
            if (!wxGetApp().getAgent()) {
                BOOST_LOG_TRIVIAL(info) << "publish: no agent";
                return;
}

            //if (GUI::wxGetApp().plater()->model().objects.empty()) return;
            wxGetApp().open_mall_page_dialog();
        });
#endif
}

static void add_common_view_menu_items(wxMenu* view_menu, MainFrame* mainFrame, std::function<bool(void)> can_change_view)
{
    // The camera control accelerators are captured by GLCanvas3D::on_char().
    append_menu_item(view_menu, wxID_ANY, _L("Default View") + "\t" + ctrl + "0", _L("Default View"), [mainFrame](wxCommandEvent&) {
        mainFrame->select_view("plate");
        mainFrame->plater()->get_current_canvas3D()->zoom_to_bed();
        },
        "", nullptr, [can_change_view]() { return can_change_view(); }, mainFrame);
    //view_menu->AppendSeparator();
    //TRN To be shown in the main menu View->Top
    append_menu_item(view_menu, wxID_ANY, _L("Top") + "\t" + ctrl + "1", _L("Top View"), [mainFrame](wxCommandEvent&) { mainFrame->select_view("top"); },
        "", nullptr, [can_change_view]() { return can_change_view(); }, mainFrame);
    //TRN To be shown in the main menu View->Bottom
    append_menu_item(view_menu, wxID_ANY, _L("Bottom") + "\t" + ctrl + "2", _L("Bottom View"), [mainFrame](wxCommandEvent&) { mainFrame->select_view("bottom"); },
        "", nullptr, [can_change_view]() { return can_change_view(); }, mainFrame);
    append_menu_item(view_menu, wxID_ANY, _L("Front") + "\t" + ctrl + "3", _L("Front View"), [mainFrame](wxCommandEvent&) { mainFrame->select_view("front"); },
        "", nullptr, [can_change_view]() { return can_change_view(); }, mainFrame);
    append_menu_item(view_menu, wxID_ANY, _L("Rear") + "\t" + ctrl + "4", _L("Rear View"), [mainFrame](wxCommandEvent&) { mainFrame->select_view("rear"); },
        "", nullptr, [can_change_view]() { return can_change_view(); }, mainFrame);
    append_menu_item(view_menu, wxID_ANY, _L("Left") + "\t" + ctrl + "5", _L("Left View"), [mainFrame](wxCommandEvent&) { mainFrame->select_view("left"); },
        "", nullptr, [can_change_view]() { return can_change_view(); }, mainFrame);
    append_menu_item(view_menu, wxID_ANY, _L("Right") + "\t" + ctrl + "6", _L("Right View"), [mainFrame](wxCommandEvent&) { mainFrame->select_view("right"); },
        "", nullptr, [can_change_view]() { return can_change_view(); }, mainFrame);
}

void MainFrame::init_menubar_as_editor()
{
#ifdef __APPLE__
    m_menubar = new wxMenuBar();
#endif
   
    auto report_file_menu_event = [](int function_item) {
        try {
            if(wxGetApp().is_privacy_checked()) {
                json js;
                js["type_code"] = "slice811";
                js["client_id"] = wxGetApp().get_client_id();
                js["function_item"] = function_item;
                js["operation_date"] = Slic3r::Utils::utc_timestamp(Slic3r::Utils::get_current_time_utc());
                js["app_version"] = GUI_App::format_display_version().c_str();
                wxGetApp().track_event("operate_file_menu", js.dump());
            }
        } catch (...) {}
    };

    // File menu
    wxMenu* fileMenu = new wxMenu;
    {
//#ifdef __APPLE__
//        // New Window
//        append_menu_item(fileMenu, wxID_ANY, _L("New Window"), _L("Start a new window"),
//                         [](wxCommandEvent&) { start_new_slicer(); }, "", nullptr,
//                         [this] { return m_plater != nullptr && wxGetApp().app_config->get("app", "single_instance") == "false"; }, this);
//#endif
        // New Project
        append_menu_item(fileMenu, wxID_ANY, _L("New Project") + "\t" + ctrl + "N", _L("Start a new project"),
            [this, &report_file_menu_event](wxCommandEvent&) 
            { 
                if (m_plater) {
                    m_plater->new_project();
                    report_file_menu_event(1);
                } 
            
            }, "", nullptr,
            [this](){return can_start_new_project(); }, this);
        // Open Project

#ifndef __APPLE__
        append_menu_item(fileMenu, wxID_ANY, _L("Open Project") + dots + "\t" + ctrl + "O", _L("Open a project file"),
            [this,&report_file_menu_event](wxCommandEvent&) { if (m_plater) m_plater->load_project();report_file_menu_event(2); }, "menu_open", nullptr,
            [this](){return can_open_project(); }, this);
#else
        append_menu_item(fileMenu, wxID_ANY, _L("Open Project") + dots + "\t" + ctrl + "O", _L("Open a project file"),
            [this,&report_file_menu_event](wxCommandEvent&) { if (m_plater) m_plater->load_project();report_file_menu_event(2); }, "", nullptr,
            [this](){return can_open_project(); }, this);
#endif

        // Recent Project
        wxMenu* recent_projects_menu = new wxMenu();
        wxMenuItem* recent_projects_submenu = append_submenu(fileMenu, recent_projects_menu, wxID_ANY, _L("Recent projects"), "");
        m_recent_projects.UseMenu(recent_projects_menu);
        Bind(wxEVT_MENU, [this, &report_file_menu_event](wxCommandEvent& evt) {
            size_t file_id = evt.GetId() - wxID_FILE1;
            wxString filename = m_recent_projects.GetHistoryFile(file_id);
                open_recent_project(file_id, filename);
                report_file_menu_event(3);
            }, wxID_FILE1, wxID_FILE1 + 49); // [5050, 5100)

        std::vector<std::string> recent_projects = wxGetApp().app_config->get_recent_projects();
        std::reverse(recent_projects.begin(), recent_projects.end());
        for (const std::string& project : recent_projects)
        {
            m_recent_projects.AddFileToHistory(from_u8(project));
        }
        m_recent_projects.LoadThumbnails();

        Bind(wxEVT_UPDATE_UI, [this](wxUpdateUIEvent& evt) {
            evt.Enable(can_open_project() && (m_recent_projects.GetCount() > 0)); 
            }, recent_projects_submenu->GetId());

        // BBS: close save project
#ifndef __APPLE__
        append_menu_item(fileMenu, wxID_ANY, _L("Save Project") + "\t" + ctrl + "S", _L("Save current project to file"),
            [this,&report_file_menu_event](wxCommandEvent&) { if (m_plater) m_plater->save_project_nogcode(false, FT_PROJECT);report_file_menu_event(4); }, "menu_save", nullptr,
            [this](){return m_plater != nullptr && can_save(); }, this);
#else
        append_menu_item(fileMenu, wxID_ANY, _L("Save Project") + "\t" + ctrl + "S", _L("Save current project to file"),
            [this,&report_file_menu_event](wxCommandEvent&) { if (m_plater) m_plater->save_project_nogcode();report_file_menu_event(4); }, "", nullptr,
            [this](){return m_plater != nullptr && can_save(); }, this);
#endif


#ifndef __APPLE__
        append_menu_item(fileMenu, wxID_ANY, _L("Save Project as") + dots + "\t" + ctrl + _L("Shift+") + "S", _L("Save current project as"),
            [this,&report_file_menu_event](wxCommandEvent&) { if (m_plater) m_plater->save_project_nogcode(true, FT_PROJECT);report_file_menu_event(5); }, "menu_save", nullptr,
            [this](){return m_plater != nullptr && can_save_as(); }, this);
#else
        append_menu_item(fileMenu, wxID_ANY, _L("Save Project as") + dots + "\t" + ctrl + _L("Shift+") + "S", _L("Save current project as"),
            [this,&report_file_menu_event](wxCommandEvent&) { if (m_plater) m_plater->save_project_nogcode(true);report_file_menu_event(5); }, "", nullptr,
            [this](){return m_plater != nullptr && can_save_as(); }, this);
#endif


        fileMenu->AppendSeparator();

        // BBS
        wxMenu *import_menu = new wxMenu();
#ifndef __APPLE__
        append_menu_item(import_menu, wxID_ANY, _L("Import 3MF/STL/STEP/SVG/OBJ/AMF") + dots + "\t" + ctrl + "I", _L("Load a model"),
            [this,&report_file_menu_event](wxCommandEvent&) { if (m_plater) {
            m_plater->add_file();report_file_menu_event(6);
        } }, "", nullptr,
            [this](){return can_add_models(); }, this);
#else
        append_menu_item(import_menu, wxID_ANY, _L("Import 3MF/STL/STEP/SVG/OBJ/AMF") + dots + "\t" + ctrl + "I", _L("Load a model"),
            [this,&report_file_menu_event](wxCommandEvent&) { if (m_plater) { m_plater->add_model();report_file_menu_event(6); } }, "", nullptr,
            [this](){return can_add_models(); }, this);
#endif
        // append_menu_item(import_menu, wxID_ANY, _L("Import Zip Archive") + dots, _L("Load models contained within a zip archive"),
        //     [this](wxCommandEvent&) { if (m_plater) m_plater->import_zip_archive(); }, "menu_import", nullptr,
        //     [this]() { return can_add_models(); });
        append_menu_item(import_menu, wxID_ANY, _L("Import Configs") + dots /*+ "\tCtrl+I"*/, _L("Load configs"),
            [this,&report_file_menu_event](wxCommandEvent&) { load_config_file(); report_file_menu_event(7);}, "", nullptr,
            [this](){return true; }, this);

        append_menu_item(
            import_menu, wxID_ANY, _L("Import 5.x Presets") + dots /*+ "\tCtrl+I"*/, _L("Import 5.x Presets"),
            [this,&report_file_menu_event](wxCommandEvent&) { loadOldPresetsFromFolder(); report_file_menu_event(8);}, "", nullptr, [this]() { return true; }, this);

        append_submenu(fileMenu, import_menu, wxID_ANY, _L("Import"), "");
        //append_menu_item(
        //    import_menu, wxID_ANY, _L("Import Gcode") + dots /*+ "\tCtrl+I"*/, _L("Load a gcode"),
        //    [this,&report_file_menu_event](wxCommandEvent&) {
        //        if (m_plater) {
        //            m_plater->load_gcode();
        //            report_file_menu_event(9);
        //        }
        //    },
        //    "menu_import", nullptr, [this]() { return true; }, this);


        wxMenu* export_menu = new wxMenu();
        // BBS export as STL
        append_menu_item(export_menu, wxID_ANY, _L("Export all objects as one STL") + dots, _L("Export all objects as one STL"),
            [this,&report_file_menu_event](wxCommandEvent&) { if (m_plater) m_plater->export_stl(); report_file_menu_event(10); }, "", nullptr,
            [this](){return can_export_model(); }, this);
        append_menu_item(export_menu, wxID_ANY, _L("Export all objects as STLs") + dots, _L("Export all objects as STLs"),
            [this,&report_file_menu_event](wxCommandEvent&) { if (m_plater) m_plater->export_stl(false, false, true);report_file_menu_event(11); }, "", nullptr,
            [this](){return can_export_model(); }, this);
        append_menu_item(export_menu, wxID_ANY, _L("Export Generic 3MF") + dots/* + "\tCtrl+G"*/, _L("Export 3mf file without using some 3mf-extensions"),
            [this,&report_file_menu_event](wxCommandEvent&) { if (m_plater) m_plater->export_core_3mf(); report_file_menu_event(12); }, "", nullptr,
            [this](){return can_export_model(); }, this);
        // BBS export .gcode.3mf
        //append_menu_item(export_menu, wxID_ANY, _L("Export plate sliced file") + dots + "\t" + ctrl + "G", _L("Export current sliced file"),
        //    [this, &report_file_menu_event](wxCommandEvent&) { if (m_plater) wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_EXPORT_SLICED_FILE)); report_file_menu_event(13); }, "menu_export_sliced_file", nullptr,
        //    [this](){return can_export_gcode(); }, this);

        append_menu_item(export_menu, wxID_ANY, _L("Export G-code") + dots + "\t" + ctrl + "G", _L("Export current plate as G-code"),
            [this, &report_file_menu_event](wxCommandEvent&) { if (m_plater) print_plate(eExportSlicedFile); report_file_menu_event(13); }, "", nullptr,
            [this](){return can_export_gcode(); }, this);

        append_menu_item(export_menu, wxID_ANY, _L("Export all plate sliced file") + dots/* + "\tCtrl+G"*/, _L("Export all plate sliced file"),
            [this, &report_file_menu_event](wxCommandEvent&) { if (m_plater) print_plate(eExportAllSlicedFile); report_file_menu_event(14); }, "", nullptr,
            [this]() {return can_export_all_gcode(); }, this);

        //append_menu_item(export_menu, wxID_ANY, _L("Export G-code") + dots/* + "\tCtrl+G"*/, _L("Export current plate as G-code"),
        //    [this,&report_file_menu_event](wxCommandEvent&) { if (m_plater) m_plater->export_gcode(false); report_file_menu_event(15); }, "menu_export_gcode", nullptr,
        //    [this]() {return can_export_gcode(); }, this);

        append_menu_item(
            export_menu, wxID_ANY, _L("Export Presets") + dots /* + "\tCtrl+E"*/, _L("Export current configuration to files"),
            [this, &report_file_menu_event](wxCommandEvent&) { export_presets(); report_file_menu_event(16); }, "", nullptr, []() { return true; }, this);

        append_submenu(fileMenu, export_menu, wxID_ANY, _L("Export"), "");

        append_menu_item(
            fileMenu, wxID_ANY, _L("Upload (3mf) to CrealityCloud"), _L("Upload to CrealityCloud"),
            [this](wxCommandEvent&) {
                wxGetApp().open_upload_3mf();
            }, "", nullptr,
            [this]() { return m_plater != nullptr && !m_plater->model().objects.empty(); }, this);

        fileMenu->AppendSeparator();

#ifndef __APPLE__
        append_menu_item(fileMenu, wxID_EXIT, _L("Quit"), wxString::Format(_L("Quit")),
            [this](wxCommandEvent&) { Close(false); }, "menu_exit", nullptr);
#else
        append_menu_item(fileMenu, wxID_EXIT, _L("Quit"), wxString::Format(_L("Quit")),
            [this](wxCommandEvent&) { Close(false); }, "", nullptr);
#endif
    }

    // Edit menu
    wxMenu* editMenu = nullptr;
    if (m_plater != nullptr)
    {
        editMenu = new wxMenu();
    #ifdef __APPLE__
        // Backspace sign
        wxString hotkey_delete = "\u232b";
    #else
        wxString hotkey_delete = "Del";
    #endif

    auto handle_key_event = [](wxKeyEvent& evt) {
        if (wxGetApp().imgui()->update_key_data(evt)) {
            wxGetApp().plater()->get_current_canvas3D()->render();
            return true;
        }
        return false;
    };
#ifndef __APPLE__
        // BBS undo
        append_menu_item(editMenu, wxID_ANY, _L("Undo") + "\t" + ctrl + "Z",
            _L("Undo"), [this](wxCommandEvent&) { m_plater->undo(); },
            "menu_undo", nullptr, [this](){return m_plater->can_undo(); }, this);
        // BBS redo
        append_menu_item(editMenu, wxID_ANY, _L("Redo") + "\t" + ctrl + "Y",
            _L("Redo"), [this](wxCommandEvent&) { m_plater->redo(); },
            "menu_redo", nullptr, [this](){return m_plater->can_redo(); }, this);
        editMenu->AppendSeparator();
        // BBS Cut TODO
        append_menu_item(editMenu, wxID_ANY, _L("Cut") + "\t" + ctrl + "X",
            _L("Cut selection to clipboard"), [this](wxCommandEvent&) {m_plater->cut_selection_to_clipboard(); },
            "menu_cut", nullptr, [this]() {return m_plater->can_copy_to_clipboard(); }, this);
        // BBS Copy
        append_menu_item(editMenu, wxID_ANY, _L("Copy") + "\t" + ctrl + "C",
            _L("Copy selection to clipboard"), [this](wxCommandEvent&) { m_plater->copy_selection_to_clipboard(); },
            "menu_copy", nullptr, [this](){return m_plater->can_copy_to_clipboard(); }, this);
        // BBS Paste
        append_menu_item(editMenu, wxID_ANY, _L("Paste") + "\t" + ctrl + "V",
            _L("Paste clipboard"), [this](wxCommandEvent&) { m_plater->paste_from_clipboard(); },
            "menu_paste", nullptr, [this](){return m_plater->can_paste_from_clipboard(); }, this);
        // BBS Delete selected
        append_menu_item(editMenu, wxID_ANY, _L("Delete selected") + "\t" + _L("Del"),
            _L("Deletes the current selection"),[this](wxCommandEvent&) { m_plater->remove_selected(); },
            "", nullptr, [this](){return can_delete(); }, this);
        //BBS: delete all
        append_menu_item(editMenu, wxID_ANY, _L("Delete all") + "\t" + ctrl + "D",
            _L("Deletes all objects"),[this](wxCommandEvent&) { m_plater->delete_all_objects_from_model(); },
            "", nullptr, [this](){return can_delete_all(); }, this);
        editMenu->AppendSeparator();
        // BBS Clone Selected
        append_menu_item(editMenu, wxID_ANY, _L("Clone selected") + "\t" + ctrl + "K",
            _L("Clone copies of selections"),[this](wxCommandEvent&) {
                //m_plater->clone_selection();
                m_plater->get_current_canvas3D()->triger_extra_render_event(GLCanvas3D::ERenderEvent::ObjectCloneOptions);
            },
            "", nullptr, [this](){return can_clone(); }, this);
        editMenu->AppendSeparator();
#else
        // BBS undo
        append_menu_item(editMenu, wxID_ANY, _L("Undo") + "\t" + ctrl + "Z",
            _L("Undo"), [this, handle_key_event](wxCommandEvent&) {
                wxKeyEvent e;
                e.SetEventType(wxEVT_KEY_DOWN);
                e.SetControlDown(true);
                e.m_keyCode = 'Z';
                if (handle_key_event(e)) {
                    return;
                }
                m_plater->undo(); },
            "", nullptr, [this](){return m_plater->can_undo(); }, this);
        // BBS redo
        append_menu_item(editMenu, wxID_ANY, _L("Redo") + "\t" + ctrl + "Y",
            _L("Redo"), [this, handle_key_event](wxCommandEvent&) {
                wxKeyEvent e;
                e.SetEventType(wxEVT_KEY_DOWN);
                e.SetControlDown(true);
                e.m_keyCode = 'Y';
                if (handle_key_event(e)) {
                    return;
                }
                m_plater->redo(); },
            "", nullptr, [this](){return m_plater->can_redo(); }, this);
        editMenu->AppendSeparator();
        // BBS Cut TODO
        append_menu_item(editMenu, wxID_ANY, _L("Cut") + "\t" + ctrl + "X",
            _L("Cut selection to clipboard"), [this, handle_key_event](wxCommandEvent&) {
                wxKeyEvent e;
                e.SetEventType(wxEVT_KEY_DOWN);
                e.SetControlDown(true);
                e.m_keyCode = 'X';
                if (handle_key_event(e)) {
                    return;
                }
                m_plater->cut_selection_to_clipboard(); },
            "", nullptr, [this]() {return m_plater->can_copy_to_clipboard(); }, this);
        // BBS Copy
        append_menu_item(editMenu, wxID_ANY, _L("Copy") + "\t" + ctrl + "C",
            _L("Copy selection to clipboard"), [this, handle_key_event](wxCommandEvent&) {
                wxKeyEvent e;
                e.SetEventType(wxEVT_KEY_DOWN);
                e.SetControlDown(true);
                e.m_keyCode = 'C';
                if (handle_key_event(e)) {
                    return;
                }
                m_plater->copy_selection_to_clipboard(); },
            "", nullptr, [this](){return m_plater->can_copy_to_clipboard(); }, this);
        // BBS Paste
        append_menu_item(editMenu, wxID_ANY, _L("Paste") + "\t" + ctrl + "V",
            _L("Paste clipboard"), [this, handle_key_event](wxCommandEvent&) {
                wxKeyEvent e;
                e.SetEventType(wxEVT_KEY_DOWN);
                e.SetControlDown(true);
                e.m_keyCode = 'V';
                if (handle_key_event(e)) {
                    return;
                }
                m_plater->paste_from_clipboard(); },
            "", nullptr, [this](){return m_plater->can_paste_from_clipboard(); }, this);
#if 0
        // BBS Delete selected
        append_menu_item(editMenu, wxID_ANY, _L("Delete selected") + "\tBackSpace",
            _L("Deletes the current selection"),[this](wxCommandEvent&) { 
                m_plater->remove_selected();
            },
            "", nullptr, [this](){return can_delete(); }, this);
#endif
        //BBS: delete all
        append_menu_item(editMenu, wxID_ANY, _L("Delete all") + "\t" + ctrl + "D",
            _L("Deletes all objects"),[this, handle_key_event](wxCommandEvent&) {
                wxKeyEvent e;
                e.SetEventType(wxEVT_KEY_DOWN);
                e.SetControlDown(true);
                e.m_keyCode = 'D';
                if (handle_key_event(e)) {
                    return;
                }
                m_plater->delete_all_objects_from_model(); },
            "", nullptr, [this](){return can_delete_all(); }, this);
        editMenu->AppendSeparator();
        // BBS Clone Selected
        append_menu_item(editMenu, wxID_ANY, _L("Clone selected") + "\t" + ctrl + "K",
            _L("Clone copies of selections"),[this, handle_key_event](wxCommandEvent&) {
                wxKeyEvent e;
                e.SetEventType(wxEVT_KEY_DOWN);
                e.SetControlDown(true);
                e.m_keyCode = 'M';
                if (handle_key_event(e)) {
                    return;
                }

                // （MAC）清理ctrl键的状态，避免从菜单点击过来的，被系统认为ctrl是按下的
                ImGuiIO& io = ImGui::GetIO();
                io.KeyCtrl  = false;

                //m_plater->clone_selection();
                m_plater->get_current_canvas3D()->triger_extra_render_event(GLCanvas3D::ERenderEvent::ObjectCloneOptions);
            },
            "", nullptr, [this](){return can_clone(); }, this);
        editMenu->AppendSeparator();
#endif

        // BBS Select All
        append_menu_item(editMenu, wxID_ANY, _L("Select all") + "\t" + ctrl + "A",
            _L("Selects all objects"), [this, handle_key_event](wxCommandEvent&) { 
                wxKeyEvent e;
                e.SetEventType(wxEVT_KEY_DOWN);
                e.SetControlDown(true);
                e.m_keyCode = 'A';
                if (handle_key_event(e)) {
                    return;
                }
                m_plater->select_all(); },
            "", nullptr, [this](){return can_select(); }, this);
        // BBS Deslect All
        append_menu_item(editMenu, wxID_ANY, _L("Deselect all") + "\tEsc",
            _L("Deselects all objects"), [this, handle_key_event](wxCommandEvent&) {
                wxKeyEvent e;
                e.SetEventType(wxEVT_KEY_DOWN);
                e.m_keyCode = WXK_ESCAPE;
                if (handle_key_event(e)) {
                    return;
                }
#ifdef __APPLE__
                // macOS can route Esc to this menu before the canvas sees it.
                // Keep the paint target selected until the normal tool exit
                // has published the last stroke to the model.
                auto* canvas = m_plater->get_view3D_canvas3D();
                if (canvas && canvas->get_gizmos_manager().is_paint_gizmo() &&
                    m_plater->defer_gizmo_action([plater = m_plater] { plater->deselect_all(); }, true))
                    return;
#endif
                m_plater->deselect_all(); },
            "", nullptr, [this](){return can_deselect(); }, this);
        //editMenu->AppendSeparator();
        //append_menu_check_item(editMenu, wxID_ANY, _L("Show Model Mesh(TODO)"),
        //    _L("Display triangles of models"), [this](wxCommandEvent& evt) {
        //        wxGetApp().app_config->set_bool("show_model_mesh", evt.GetInt() == 1);
        //    }, nullptr, [this]() {return can_select(); }, [this]() { return wxGetApp().app_config->get("show_model_mesh").compare("true") == 0; }, this);
        //append_menu_check_item(editMenu, wxID_ANY, _L("Show Model Shadow(TODO)"), _L("Display shadow of objects"),
        //    [this](wxCommandEvent& evt) {
        //        wxGetApp().app_config->set_bool("show_model_shadow", evt.GetInt() == 1);
        //    }, nullptr, [this]() {return can_select(); }, [this]() { return wxGetApp().app_config->get("show_model_shadow").compare("true") == 0; }, this);
        //editMenu->AppendSeparator();
        //append_menu_check_item(editMenu, wxID_ANY, _L("Show Printable Box(TODO)"), _L("Display printable box"),
        //    [this](wxCommandEvent& evt) {
        //        wxGetApp().app_config->set_bool("show_printable_box", evt.GetInt() == 1);
        //    }, nullptr, [this]() {return can_select(); }, [this]() { return wxGetApp().app_config->get("show_printable_box").compare("true") == 0; }, this);
    }

    // BBS

    //publish menu

    /*if (m_plater) {
        publishMenu = new wxMenu();
        add_common_publish_menu_items(publishMenu, this);
        publishMenu->AppendSeparator();
    }*/

    // View menu
    wxMenu* viewMenu = nullptr;
    if (m_plater) {
        viewMenu = new wxMenu();
        add_common_view_menu_items(viewMenu, this, std::bind(&MainFrame::can_change_view, this));
        viewMenu->AppendSeparator();

        //BBS perspective view
        wxWindowID camera_id_base = wxWindow::NewControlId(int(wxID_CAMERA_COUNT));
        auto perspective_item = append_menu_radio_item(viewMenu, wxID_CAMERA_PERSPECTIVE + camera_id_base, _L("Use Perspective View"), _L("Use Perspective View"),
            [this](wxCommandEvent&) {
                wxGetApp().app_config->set_bool("use_perspective_camera", true);
                wxGetApp().update_ui_from_settings();
            }, nullptr);
        //BBS orthogonal view
        auto orthogonal_item = append_menu_radio_item(viewMenu, wxID_CAMERA_ORTHOGONAL + camera_id_base, _L("Use Orthogonal View"), _L("Use Orthogonal View"),
            [this](wxCommandEvent&) {
                wxGetApp().app_config->set_bool("use_perspective_camera", false);
                wxGetApp().update_ui_from_settings();
            }, nullptr);
        if (wxGetApp().app_config->get("use_perspective_camera").compare("true") == 0)
            viewMenu->Check(wxID_CAMERA_PERSPECTIVE + camera_id_base, true);
        else
            viewMenu->Check(wxID_CAMERA_ORTHOGONAL + camera_id_base, true);

        viewMenu->AppendSeparator();
        append_menu_check_item(viewMenu, wxID_ANY, _L("Show &Wireframe"), _L("Show wireframes in 3D scene"),
            [this](wxCommandEvent&) { m_plater->toggle_show_wireframe(); m_plater->get_current_canvas3D()->post_event(SimpleEvent(wxEVT_PAINT)); }, this,
            [this]() { return m_plater->is_wireframe_enabled()&&plater()->is_view3D_shown(); }, [this]() { return m_plater->is_show_wireframe(); }, this);

        viewMenu->AppendSeparator();
        append_menu_check_item(viewMenu, wxID_ANY, _L("Show &G-code Window") + "\tC", _L("Show g-code window in Previce scene"),
            [this](wxCommandEvent &) {
                wxGetApp().toggle_show_gcode_window();
                m_plater->get_current_canvas3D()->post_event(SimpleEvent(wxEVT_PAINT));
            },
            this, [this]() { return m_tabpanel->GetSelection() == tpPreview; },
            [this]() { return wxGetApp().show_gcode_window(); }, this);

        append_menu_check_item(
            viewMenu, wxID_ANY, _L("Show 3D Navigator"), _L("Show 3D navigator in Prepare and Preview scene"),
            [this](wxCommandEvent&) {
                wxGetApp().toggle_show_3d_navigator();
                m_plater->get_current_canvas3D()->post_event(SimpleEvent(wxEVT_PAINT));
            },
            this, [this]() { return m_tabpanel->GetSelection() == TabPosition::tp3DEditor || m_tabpanel->GetSelection() == TabPosition::tpPreview; },
            [this]() { return wxGetApp().show_3d_navigator(); }, this);

        append_menu_item(
            viewMenu, wxID_ANY, _L("Reset Window Layout"), _L("Reset to default window layout"),
            [this](wxCommandEvent&) { m_plater->reset_window_layout(); }, "", this,
            [this]() {
                return (m_tabpanel->GetSelection() == TabPosition::tp3DEditor || m_tabpanel->GetSelection() == TabPosition::tpPreview) &&
                       m_plater->is_sidebar_enabled();
            },
            this);

        viewMenu->AppendSeparator();
        append_menu_check_item(viewMenu, wxID_ANY, _L("Show &Labels") + "\t" + ctrl + "E", _L("Show object labels in 3D scene"),
            [this](wxCommandEvent&) { m_plater->show_view3D_labels(!m_plater->are_view3D_labels_shown()); m_plater->get_current_canvas3D()->post_event(SimpleEvent(wxEVT_PAINT)); }, this,
            [this]() { return m_plater->is_view3D_shown(); }, [this]() { return m_plater->are_view3D_labels_shown(); }, this);

        append_menu_check_item(viewMenu, wxID_ANY, _L("Show &Overhang"), _L("Show object overhang highlight in 3D scene"),
            [this](wxCommandEvent &) {
                m_plater->show_view3D_overhang(!m_plater->is_view3D_overhang_shown());
                m_plater->get_current_canvas3D()->post_event(SimpleEvent(wxEVT_PAINT));
            },
            this, [this]() { return m_plater->is_view3D_shown(); }, [this]() { return m_plater->is_view3D_overhang_shown(); }, this);
        /*viewMenu->AppendSeparator();
        append_menu_check_item(viewMenu, wxID_ANY, _L("Show &Wireframe") + "\tCtrl+Shift+Enter", _L("Show wireframes in 3D scene"),
            [this](wxCommandEvent&) { m_plater->toggle_show_wireframe(); m_plater->get_current_canvas3D()->post_event(SimpleEvent(wxEVT_PAINT)); }, this,
            [this]() { return m_plater->is_wireframe_enabled(); }, [this]() { return m_plater->is_show_wireframe(); }, this);*/

        //viewMenu->AppendSeparator();
        ////BBS orthogonal view
        //append_menu_check_item(viewMenu, wxID_ANY, _L("Show Edges(TODO)"), _L("Show Edges"),
        //    [this](wxCommandEvent& evt) {
        //        wxGetApp().app_config->set("show_build_edges", evt.GetInt() == 1 ? "true" : "false");
        //    }, nullptr, [this]() {return can_select(); }, [this]() {
        //        std::string show_build_edges = wxGetApp().app_config->get("show_build_edges");
        //        return show_build_edges.compare("true") == 0;
        //    }, this);
    }

    wxWindowID config_id_base = wxWindow::NewControlId(int(ConfigMenuCnt));
    //TODO remove
    //auto config_wizard_name = _(ConfigWizard::name(true) + "(Debug)");
    //const auto config_wizard_tooltip = from_u8((boost::format(_utf8(L("Run %s"))) % config_wizard_name).str());
    //auto config_item = new wxMenuItem(m_topbar->GetTopMenu(), ConfigMenuWizard + config_id_base, config_wizard_name, config_wizard_tooltip);
#ifdef __APPLE__
    wxWindowID bambu_studio_id_base = wxWindow::NewControlId(int(2));
    wxMenu* parent_menu = m_menubar->OSXGetAppleMenu();
    //auto preference_item = new wxMenuItem(parent_menu, CrealityPrintMenuPreferences + bambu_studio_id_base, _L("Preferences") + "\tCtrl+,", "");
#else
    wxMenu* parent_menu = m_topbar->GetTopMenu();
    auto preference_item = new wxMenuItem(parent_menu, ConfigMenuPreferences + config_id_base, _L("Preferences") + "\t" + ctrl + "P", "");

#endif
    //auto printer_item = new wxMenuItem(parent_menu, ConfigMenuPrinter + config_id_base, _L("Printer"), "");
    //auto language_item = new wxMenuItem(parent_menu, ConfigMenuLanguage + config_id_base, _L("Switch Language"), "");
//    parent_menu->Bind(wxEVT_MENU, [this, config_id_base](wxEvent& event) {
//        switch (event.GetId() - config_id_base) {
//        //case ConfigMenuLanguage:
//        //{
//        //    /* Before change application language, let's check unsaved changes on 3D-Scene
//        //     * and draw user's attention to the application restarting after a language change
//        //     */
//        //    {
//        //        // the dialog needs to be destroyed before the call to switch_language()
//        //        // or sometimes the application crashes into wxDialogBase() destructor
//        //        // so we put it into an inner scope
//        //        wxString title = _L("Language selection");
//        //        wxMessageDialog dialog(nullptr,
//        //            _L("Switching the language requires application restart.\n") + "\n\n" +
//        //            _L("Do you want to continue?"),
//        //            title,
//        //            wxICON_QUESTION | wxOK | wxCANCEL);
//        //        if (dialog.ShowModal() == wxID_CANCEL)
//        //            return;
//        //    }
//
//        //    wxGetApp().switch_language();
//        //    break;
//        //}
//        //case ConfigMenuWizard:
//        //{
//        //    wxGetApp().run_wizard(ConfigWizard::RR_USER);
//        //    break;
//        //}
//        case ConfigMenuPrinter:
//        {
//            wxGetApp().params_dialog()->Popup();
//            wxGetApp().get_tab(Preset::TYPE_PRINTER)->restore_last_select_item();
//            break;
//        }
//        case ConfigMenuPreferences:
//        {
//            CallAfter([this] {
//                PreferencesDialog dlg(this);
//                dlg.ShowModal();
//#if ENABLE_GCODE_LINES_ID_IN_H_SLIDER
//                if (dlg.seq_top_layer_only_changed() || dlg.seq_seq_top_gcode_indices_changed())
//#else
//                if (dlg.seq_top_layer_only_changed())
//#endif // ENABLE_GCODE_LINES_ID_IN_H_SLIDER
//                    plater()->refresh_print();
//#if ENABLE_CUSTOMIZABLE_FILES_ASSOCIATION_ON_WIN
//#ifdef _WIN32
//                /*
//                if (wxGetApp().app_config()->get("associate_3mf") == "true")
//                    wxGetApp().associate_3mf_files();
//                if (wxGetApp().app_config()->get("associate_stl") == "true")
//                    wxGetApp().associate_stl_files();
//                /*if (wxGetApp().app_config()->get("associate_step") == "true")
//                    wxGetApp().associate_step_files();*/
//#endif // _WIN32
//#endif
//            });
//            break;
//        }
//        default:
//            break;
//        }
//    });

#ifdef __APPLE__
    wxString about_title = wxString::Format(_L("&About %s"), SLIC3R_APP_FULL_NAME);
    //auto about_item = new wxMenuItem(parent_menu, CrealityPrintMenuAbout + bambu_studio_id_base, about_title, "");
        //parent_menu->Bind(wxEVT_MENU, [this, bambu_studio_id_base](wxEvent& event) {
        //    switch (event.GetId() - bambu_studio_id_base) {
        //        case CrealityPrintMenuAbout:
        //            Slic3r::GUI::about();
        //            break;
        //        case CrealityPrintMenuPreferences:
        //            CallAfter([this] {
        //                PreferencesDialog dlg(this);
        //                dlg.ShowModal();
        //#if ENABLE_GCODE_LINES_ID_IN_H_SLIDER
        //                if (dlg.seq_top_layer_only_changed() || dlg.seq_seq_top_gcode_indices_changed())
        //#else
        //                if (dlg.seq_top_layer_only_changed())
        //#endif // ENABLE_GCODE_LINES_ID_IN_H_SLIDER
        //                    plater()->refresh_print();
        //            });
        //            break;
        //        default:
        //            break;
        //    }
        //});
    //parent_menu->Insert(0, about_item);
    append_menu_item(
        parent_menu, wxID_ANY, _L(about_title), "",
        [this](wxCommandEvent &) { Slic3r::GUI::about();},
        "", nullptr, []() { return true; }, this, 0);
    append_menu_item(
        parent_menu, wxID_ANY, _L("Preferences") + "\t" + ctrl + ",", "",
        [](wxCommandEvent &) { wxGetApp().open_preferences(); },
        "", nullptr, []() { return true; }, this, 1);
    //parent_menu->Insert(1, preference_item);
#endif
     //calibration menu
    wxMenu * calibMenu = new wxMenu();
    append_menu_item(calibMenu, wxID_ANY, _L("Temperature"), _L("Temperature Calibration"),
        [this](wxCommandEvent&) {
            Temp_Calibration_Dlg((wxWindow*)this, wxID_ANY, m_plater).ShowModal();
        }, "", nullptr,
        [this]() {return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;; }, this);
    auto flowrate_menu = new wxMenu();
    append_menu_item(
        flowrate_menu, wxID_ANY, _L("Pass 1"), _L("Flow rate test - Pass 1"),
        [this](wxCommandEvent&) { if (m_plater) m_plater->calib_flowrate(1); }, "", nullptr,
        [this]() {return m_plater->is_view3D_shown()&& m_tabpanel->GetSelection() == TabPosition::tp3DEditor;; }, this);


    //append_menu_item(flowrate_menu, wxID_ANY, _L("Pass 2"), _L("Flow rate test - Pass 2"),
    //    [this](wxCommandEvent&) { if (m_plater) m_plater->calib_flowrate(2); }, "", nullptr,
    //    [this]() {return m_plater->is_view3D_shown();; }, this);

    // creality add
    append_menu_item(
        flowrate_menu, wxID_ANY, _L("Pass 2"), _L("Flow rate test - Pass 2"),
        [this](wxCommandEvent&) {
            if (!m_high_flowrate_dlg)
                m_high_flowrate_dlg = new High_Flowrate_Dlg((wxWindow*) this, wxID_ANY, m_plater);
            m_high_flowrate_dlg->ShowModal();
        },
        "", nullptr,
        [this]() {
            return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
            ;
        },
        this);
    //calibMenu->AppendSubMenu(flowrate_menu, _L("Flow rate"));
    append_submenu(
        calibMenu, flowrate_menu, wxID_ANY, _L("Flow rate"), _L("Flow rate"), "",
        [this]() {
            return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
            ;
        },
        this);


    append_menu_item(calibMenu, wxID_ANY, _L("Pressure advance"), _L("Pressure advance"),
        [this](wxCommandEvent&) {
            if (!m_pa_calib_dlg)
                m_pa_calib_dlg = new PA_Calibration_Dlg((wxWindow*)this, wxID_ANY, m_plater);
            m_pa_calib_dlg->ShowModal();
        }, "", nullptr,
        [this]() {return m_plater->is_view3D_shown()&& m_tabpanel->GetSelection() == TabPosition::tp3DEditor;; }, this);

    append_menu_item(calibMenu, wxID_ANY, _L("XY Offset"), _L("XY Offset Calibration"),
        [this](wxCommandEvent&) {
            if (!m_xy_offset_calib_dlg)
                m_xy_offset_calib_dlg = new XY_Offset_Calibration_Dlg((wxWindow*)this, wxID_ANY, m_plater);
            m_xy_offset_calib_dlg->ShowModal();
       }, "", nullptr,
        [this]() {return m_plater->is_view3D_shown()&& m_tabpanel->GetSelection() == TabPosition::tp3DEditor;; }, this);

    // creality add
    auto retraction_test = new wxMenu();
    append_menu_item(
        retraction_test, wxID_ANY, _L("Retraction distance test"), _L("Retraction distance test"),
        [this](wxCommandEvent&) {
            if (!m_retraction_calib_dlg)
                m_retraction_calib_dlg = new Retraction_Test_Dlg((wxWindow*) this, wxID_ANY, m_plater);
            m_retraction_calib_dlg->ShowModal();
        },
        "", nullptr,
        [this]() {
            return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
            ;
        },
        this);
    append_menu_item(
        retraction_test, wxID_ANY, _L("Retraction speed test"), _L("Retraction speed test"),
        [this](wxCommandEvent&) {
            if (!m_retraction_speed_calib_dlg)
                m_retraction_speed_calib_dlg = new Retraction_Speed_Dlg((wxWindow*) this, wxID_ANY, m_plater);
            m_retraction_speed_calib_dlg->ShowModal();
        },
        "", nullptr,
        [this]() {
            return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
            ;
        },
        this);
    //calibMenu->AppendSubMenu(retraction_test, _L("Retraction test"));
    append_submenu(
        calibMenu, retraction_test, wxID_ANY, _L("Retraction test"), _L("Retraction test"), "",
        [this]() {
            return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
            ;
        },
        this);
        
    append_menu_item(calibMenu, wxID_ANY, _L("Tolerance Test"), _L("Tolerance Test"),
        [this](wxCommandEvent&) {
            {
                const auto _name = wxString::Format(L"Tolerance Test");
                if (m_plater->new_project(false, false, _name) == wxID_CANCEL)
                    return;
            }
        m_plater->add_model(false, Slic3r::resources_dir() + "/calib/tolerance_test/CrealityToleranceTest.stl");
        }, "", nullptr,
        [this]() {return m_plater->is_view3D_shown()&& m_tabpanel->GetSelection() == TabPosition::tp3DEditor;; }, this);

    append_menu_item(
        calibMenu, wxID_ANY, _L("Max flowrate"), _L("Max flowrate"),
        [this](wxCommandEvent&) {
            if (!m_vol_test_dlg)
                m_vol_test_dlg = new MaxVolumetricSpeed_Test_Dlg((wxWindow*) this, wxID_ANY, m_plater);
            m_vol_test_dlg->ShowModal();
        },
        "", nullptr,
        [this]() {return m_plater->is_view3D_shown()&& m_tabpanel->GetSelection() == TabPosition::tp3DEditor;; }, this);

    if (Slic3r::GUI::wxGetApp().isAlpha())
    {
        append_menu_item(
            calibMenu, wxID_ANY, _L("VFA"), _L("VFA"),
            [this](wxCommandEvent&) {
                if (!m_vfa_test_dlg)
                    m_vfa_test_dlg = new VFA_Test_Dlg((wxWindow*)this, wxID_ANY, m_plater);
                m_vfa_test_dlg->ShowModal();
            },
            "", nullptr,
            [this]() {return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;; }, this);

        // creality add
        auto speed_menu = new wxMenu();
        append_menu_item(
            speed_menu, wxID_ANY, _L("Limit speed"), _L("Limit speed"),
            [this](wxCommandEvent&) {
                if (!m_limit_speed_dlg)
                    m_limit_speed_dlg = new Limit_Speed_Dlg((wxWindow*)this, wxID_ANY, m_plater);
                m_limit_speed_dlg->ShowModal();
            },
            "", nullptr,
            [this]() {
                return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
                ;
            },
            this);
        append_menu_item(
            speed_menu, wxID_ANY, _L("Speed tower"), _L("Speed tower"),
            [this](wxCommandEvent&) {
                if (!m_speed_tower_dlg)
                    m_speed_tower_dlg = new Speed_Tower_Dlg((wxWindow*)this, wxID_ANY, m_plater);
                m_speed_tower_dlg->ShowModal();
            },
            "", nullptr,
            [this]() {
                return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
                ;
            },
            this);
        append_menu_item(
            speed_menu, wxID_ANY, _L("Jitter speed"), _L("Jitter speed"),
            [this](wxCommandEvent&) {
                if (!m_jitter_speed_dlg)
                    m_jitter_speed_dlg = new Jitter_Speed_Dlg((wxWindow*)this, wxID_ANY, m_plater);
                m_jitter_speed_dlg->ShowModal();
            },
            "", nullptr,
            [this]() {
                return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
                ;
            },
            this);
        append_menu_item(
            speed_menu, wxID_ANY, _L("Fan speed"), _L("Fan speed"),
            [this](wxCommandEvent&) {
                if (!m_fan_speed_dlg)
                    m_fan_speed_dlg = new Fan_Speed_Dlg((wxWindow*)this, wxID_ANY, m_plater);
                m_fan_speed_dlg->ShowModal();
            },
            "", nullptr,
            [this]() {
                return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
                ;
            },
            this);
        //calibMenu->AppendSubMenu(speed_menu, _L("Speed calib"));
        append_submenu(
            calibMenu, speed_menu, wxID_ANY, _L("Speed calib"), _L("Speed calib"), "",
            [this]() {
                return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
                ;
            },
            this);

        auto acc_menu = new wxMenu();
        append_menu_item(
            acc_menu, wxID_ANY, _L("Limit acceleration"), _L("Limit acceleration"),
            [this](wxCommandEvent&) {
                if (!m_limit_acc_dlg)
                    m_limit_acc_dlg = new Limit_Acceleration_Dlg((wxWindow*)this, wxID_ANY, m_plater);
                m_limit_acc_dlg->ShowModal();
            },
            "", nullptr,
            [this]() {
                return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
                ;
            },
            this);
        append_menu_item(
            acc_menu, wxID_ANY, _L("Acceleration tower"), _L("Acceleration tower"),
            [this](wxCommandEvent&) {
                if (!m_acc_tower_dlg)
                    m_acc_tower_dlg = new Acceleration_Tower_Dlg((wxWindow*)this, wxID_ANY, m_plater);
                m_acc_tower_dlg->ShowModal();
            },
            "", nullptr,
            [this]() {
                return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
                ;
            },
            this);
        append_menu_item(
            acc_menu, wxID_ANY, _L("Deceleration acceleration"), _L("Deceleration acceleration"),
            [this](wxCommandEvent&) {
                if (!m_dec_acc_dlg)
                    m_dec_acc_dlg = new Dec_Acceleration_Dlg((wxWindow*)this, wxID_ANY, m_plater);
                m_dec_acc_dlg->ShowModal();
            },
            "", nullptr,
            [this]() {
                return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
                ;
            },
            this);
        //calibMenu->AppendSubMenu(acc_menu, _L("Acceleration calib"));
        append_submenu(
            calibMenu, acc_menu, wxID_ANY, _L("Acceleration calib"), _L("Acceleration calib"), "",
            [this]() {
                return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
                ;
            },
            this);

        append_menu_item(
            calibMenu, wxID_ANY, _L("Arc fitting test"), _L("Arc fitting test"),
            [this](wxCommandEvent&) {
                if (m_plater)
                    m_plater->calib_Arc_lerance();
            },
            "", nullptr,
            [this]() {
                return m_plater->is_view3D_shown() && m_tabpanel->GetSelection() == TabPosition::tp3DEditor;
                ;
            },
            this);
    }
        append_menu_item(calibMenu, wxID_ANY, _L("Tutorial"), _L("Calibration help"),
        [this](wxCommandEvent&) {
            std::string url = "https://wiki.creality.com/zh/software/update-released/Basic-introduction/calibration-tutorial";
            if (wxGetApp().app_config->get("language") != "zh_CN" && wxGetApp().app_config->get("language") != "zh_TW")
            {
                url = "https://wiki.creality.com/en/software/update-released/Basic-introduction/calibration-tutorial";
            }
        /*    if (const std::string country_code = wxGetApp().app_config->get_country_code(); country_code == "CN") {
                url = "https://wiki.creality.com/zh/Software/creality-print/CalibrationTutorial";
            }*/
            wxLaunchDefaultBrowser(url, wxBROWSER_NEW_WINDOW);
        }, "", nullptr,
        [this]() {return m_plater->is_view3D_shown();; }, this);

    // Help menu
    auto helpMenu = generate_help_menu(this);

#ifndef __APPLE__
    m_topbar->SetFileMenu(fileMenu);
    if (editMenu)
        m_topbar->AddDropDownSubMenu(editMenu, _L("Edit"));
    if (viewMenu)
        m_topbar->AddDropDownSubMenu(viewMenu, _L("View"));
    
    auto preference_item1 = append_menu_item(
        m_topbar->GetTopMenu(), wxID_ANY, _L("Preferences") + "\t" + ctrl + "P", "",
        [this](wxCommandEvent&) {
            wxGetApp().open_preferences();
            plater()->get_current_canvas3D()->force_set_focus();
        },
        "", nullptr, []() { return true; }, this);
   
	m_topbar->AddDropDownSubMenu(calibMenu, _L("Calibration"));

    //m_topbar->AddDropDownMenuItem(printer_item);
    //m_topbar->AddDropDownMenuItem(language_item);
    //m_topbar->AddDropDownMenuItem(config_item);
    m_topbar->AddDropDownSubMenu(helpMenu, _L("Help"));

    int mode = Slic3r::GUI::wxGetApp().get_mode();
    m_topbar->update_mode(mode);

    // SoftFever calibrations

    // Flowrate
    
    // help 
    
#else
    m_menubar->Append(fileMenu, wxString::Format("&%s", _L("File")));
    if (editMenu)
        m_menubar->Append(editMenu, wxString::Format("&%s", _L("Edit")));
    if (viewMenu)
        m_menubar->Append(viewMenu, wxString::Format("&%s", _L("View")));
    /*if (publishMenu)
        m_menubar->Append(publishMenu, wxString::Format("&%s", _L("3D Models")));*/
    if(calibMenu)
        m_menubar->Append(calibMenu, wxString::Format("&%s", _L("Calibration")));
    if (helpMenu)
        m_menubar->Append(helpMenu, wxString::Format("&%s", _L("Help")));
    SetMenuBar(m_menubar);

#endif

#ifdef _MSW_DARK_MODE
    if (wxGetApp().tabs_as_menu())
        m_menubar->EnableTop(6, false);
#endif

#ifdef __APPLE__
    // This fixes a bug on Mac OS where the quit command doesn't emit window close events
    // wx bug: https://trac.wxwidgets.org/ticket/18328
    wxMenu* apple_menu = m_menubar->OSXGetAppleMenu();
    if (apple_menu != nullptr) {
        apple_menu->Bind(wxEVT_MENU, [this](wxCommandEvent &) {
            Close();
        }, wxID_EXIT);
    }
#endif // __APPLE__
}

void MainFrame::set_max_recent_count(int max)
{
    max = max < 0 ? 0 : max > 10000 ? 10000 : max;
    size_t count = m_recent_projects.GetCount();
    m_recent_projects.SetMaxFiles(max);
    if (count != m_recent_projects.GetCount()) {
        count = m_recent_projects.GetCount();
        std::vector<std::string> recent_projects;
        for (size_t i = 0; i < count; ++i) {
            recent_projects.push_back(into_u8(m_recent_projects.GetHistoryFile(i)));
        }
        wxGetApp().app_config->set_recent_projects(recent_projects);
        wxGetApp().app_config->save();
        m_webview->SendRecentList(-1);
    }
}

void MainFrame::open_menubar_item(const wxString& menu_name,const wxString& item_name)
{
    if (m_menubar == nullptr)
        return;
    // Get menu object from menubar
    int     menu_index = m_menubar->FindMenu(menu_name);
    wxMenu* menu       = m_menubar->GetMenu(menu_index);
    if (menu == nullptr) {
        BOOST_LOG_TRIVIAL(error) << "Mainframe open_menubar_item function couldn't find menu: " << menu_name;
        return;
    }
    // Get item id from menu
    int     item_id   = menu->FindItem(item_name);
    if (item_id == wxNOT_FOUND)
    {
        // try adding three dots char
        item_id = menu->FindItem(item_name + dots);
    }
    if (item_id == wxNOT_FOUND)
    {
        BOOST_LOG_TRIVIAL(error) << "Mainframe open_menubar_item function couldn't find item: " << item_name;
        return;
    }
    // wxEVT_MENU will trigger item
    wxPostEvent((wxEvtHandler*)menu, wxCommandEvent(wxEVT_MENU, item_id));
}

void MainFrame::init_menubar_as_gcodeviewer()
{
    //BBS do not show gcode viewer mebu
#if 0
    wxMenu* fileMenu = new wxMenu;
    {
        append_menu_item(fileMenu, wxID_ANY, _L("&Open G-code") + dots + "\tCtrl+O", _L("Open a G-code file"),
            [this](wxCommandEvent&) { if (m_plater != nullptr) m_plater->load_gcode(); }, "open", nullptr,
            [this]() {return m_plater != nullptr; }, this);
#ifdef __APPLE__
        append_menu_item(fileMenu, wxID_ANY, _L("Re&load from Disk") + dots + "\tCtrl+Shift+R",
            _L("Reload the plater from disk"), [this](wxCommandEvent&) { m_plater->reload_gcode_from_disk(); },
            "", nullptr, [this]() { return !m_plater->get_last_loaded_gcode().empty(); }, this);
#else
        append_menu_item(fileMenu, wxID_ANY, _L("Re&load from Disk") + sep + "F5",
            _L("Reload the plater from disk"), [this](wxCommandEvent&) { m_plater->reload_gcode_from_disk(); },
            "", nullptr, [this]() { return !m_plater->get_last_loaded_gcode().empty(); }, this);
#endif // __APPLE__
        fileMenu->AppendSeparator();
        append_menu_item(fileMenu, wxID_ANY, _L("Export &Toolpaths as OBJ") + dots, _L("Export toolpaths as OBJ"),
            [this](wxCommandEvent&) { if (m_plater != nullptr) m_plater->export_toolpaths_to_obj(); }, "export_plater", nullptr,
            [this]() {return can_export_toolpaths(); }, this);
        append_menu_item(fileMenu, wxID_ANY, _L("Open &Slicer") + dots, _L("Open Slicer"),
            [](wxCommandEvent&) { start_new_slicer(); }, "", nullptr,
            []() {return true; }, this);
        fileMenu->AppendSeparator();
        append_menu_item(fileMenu, wxID_EXIT, _L("&Quit"), wxString::Format(_L("Quit %s"), SLIC3R_APP_NAME),
            [this](wxCommandEvent&) { Close(false); });
    }

    // View menu
    wxMenu* viewMenu = nullptr;
    if (m_plater != nullptr) {
        viewMenu = new wxMenu();
        add_common_view_menu_items(viewMenu, this, std::bind(&MainFrame::can_change_view, this));
    }

    // helpmenu
    auto helpMenu = generate_help_menu();

    m_menubar = new wxMenuBar();
    m_menubar->Append(fileMenu, _L("&File"));
    if (viewMenu != nullptr) m_menubar->Append(viewMenu, _L("&View"));
    // Add additional menus from C++
    wxGetApp().add_config_menu(m_menubar);
    m_menubar->Append(helpMenu, _L("&Help"));
    SetMenuBar(m_menubar);

#ifdef __APPLE__
    // This fixes a bug on Mac OS where the quit command doesn't emit window close events
    // wx bug: https://trac.wxwidgets.org/ticket/18328
    wxMenu* apple_menu = m_menubar->OSXGetAppleMenu();
    if (apple_menu != nullptr) {
        apple_menu->Bind(wxEVT_MENU, [this](wxCommandEvent&) {
            Close();
            }, wxID_EXIT);
    }
#endif // __APPLE__
#endif
}

void MainFrame::update_menubar()
{
    if (wxGetApp().is_gcode_viewer())
        return;

    const bool is_fff = plater()->printer_technology() == ptFFF;
}

void MainFrame::reslice_now()
{
    if (m_plater)
        m_plater->reslice();
}

struct ConfigsOverwriteConfirmDialog : MessageDialog
{
    ConfigsOverwriteConfirmDialog(wxWindow *parent, wxString name, bool exported)
        : MessageDialog(parent,
                        wxString::Format(exported ? _L("A file exists with the same name: %s, do you want to override it.") :
                                                  _L("A config exists with the same name: %s, do you want to override it."),
                                         name),
                        _L(exported ? "Overwrite file" : "Overwrite config"),
                        wxYES_NO | wxNO_DEFAULT)
    {
        add_button(wxID_YESTOALL, false, _L("Yes to All"));
        add_button(wxID_NOTOALL, false, _L("No to All"));
    }
};

class ConfigsOverwriteConfirmNewDialog : public DPIDialog
{
public:
    ConfigsOverwriteConfirmNewDialog(wxWindow* parent, wxString name)
        : DPIDialog(parent ? parent : nullptr, wxID_ANY, _L("Conflict"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
    {
        this->SetBackgroundColour(*wxWHITE);
        wxGetApp().UpdateDlgDarkUI(this);
        this->SetMinSize(wxSize(FromDIP(587), FromDIP(260)));
        wxBoxSizer* m_main_sizer = new wxBoxSizer(wxVERTICAL);

        //  add top
        wxBoxSizer* pSttSizer = new wxBoxSizer(wxHORIZONTAL);
        pSttSizer->SetMinSize(wxSize(FromDIP(537), FromDIP(27)));

        wxStaticText* pSttText = new wxStaticText(this, wxID_ANY, _L("The following preset files with the same name exist"),
                                                  wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
        pSttText->SetForegroundColour(wxColour("#FFFFFF"));
        pSttText->SetFont(Label::Body_12);
        pSttText->SetSize(wxSize(FromDIP(537), FromDIP(27)));
        pSttText->SetMinSize(wxSize(FromDIP(537), FromDIP(27)));
        pSttSizer->Add(pSttText, 0, wxLeft | wxALIGN_CENTER_VERTICAL, FromDIP(0));
        pSttSizer->Layout();
        m_main_sizer->Add(pSttSizer, 0, wxEXPAND | wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(24));

        //  mid panel
        wxPanel* panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
        panel->SetMinSize(wxSize(FromDIP(537), FromDIP(176)));
        panel->SetBackgroundColour(wxColour("#36363A"));
        m_main_sizer->Add(panel, 1, wxEXPAND | wxALL, 12);

        wxBoxSizer* panel_sizer = new wxBoxSizer(wxVERTICAL);
        panel->SetSizer(panel_sizer);

        pSttSizer = new wxBoxSizer(wxHORIZONTAL);
        pSttSizer->SetMinSize(wxSize(FromDIP(537), FromDIP(24)));

        wxString ssTip = wxString::Format(_L("A file exists with the same name: %s, do you want to override it."), name);
        pSttText       = new wxStaticText(panel, wxID_ANY, ssTip, wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
        pSttText->SetForegroundColour(wxColour("#FFFFFF"));
        pSttText->SetFont(Label::Body_12);
        pSttText->SetSize(wxSize(FromDIP(537), FromDIP(24)));
        pSttText->SetMinSize(wxSize(FromDIP(537), FromDIP(24)));
        pSttSizer->Add(pSttText, 0, wxLeft | wxALIGN_CENTER_VERTICAL, FromDIP(0));
        pSttSizer->Layout();
        panel_sizer->Add(pSttSizer, 0, wxEXPAND | wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(8));

        //  add bottom button
        wxBoxSizer* pBottomBox = new wxBoxSizer(wxHORIZONTAL);
        pBottomBox->SetMinSize(wxSize(FromDIP(537), FromDIP(42)));
        pBottomBox->Add(0, 0, 1, wxEXPAND, 5);
        wxButton* pBtnCreateCopy = new wxButton(this, wxID_ANY, _L("Create Copy"), wxDefaultPosition, wxDefaultSize, wxLeft | wxBORDER_NONE);
        pBtnCreateCopy->SetFont(Label::Body_12);
        pBtnCreateCopy->SetSize(wxSize(FromDIP(128), FromDIP(32)));
        pBtnCreateCopy->SetMinSize(wxSize(FromDIP(128), FromDIP(32)));
        pBtnCreateCopy->SetForegroundColour(wxColour("#FFFFFF"));
        pBtnCreateCopy->SetBackgroundColour(wxColour("#18CC5C"));
        pBtnCreateCopy->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& e) {
            m_nClickedButtonValue = 4;
            EndModal(wxID_OK);
        });
        pBottomBox->Add(pBtnCreateCopy, 0, wxEXPAND | wxALL, FromDIP(5));
        wxButton* pBtnOverride = new wxButton(this, wxID_ANY, _L("Override"), wxDefaultPosition, wxDefaultSize, wxLeft | wxBORDER_NONE);
        pBtnOverride->SetFont(Label::Body_12);
        pBtnOverride->SetSize(wxSize(FromDIP(128), FromDIP(32)));
        pBtnOverride->SetMinSize(wxSize(FromDIP(128), FromDIP(32)));
        pBtnOverride->SetForegroundColour(wxColour("#FFFFFF"));
        pBtnOverride->SetBackgroundColour(wxColour("#6E6E72"));
        pBtnOverride->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& e) {
            m_nClickedButtonValue = 1;
            EndModal(wxID_OK);
        });
        pBottomBox->Add(pBtnOverride, 0, wxEXPAND | wxALL, FromDIP(5));
        pBottomBox->Add(0, 0, 1, wxEXPAND, FromDIP(5));
        m_main_sizer->Add(pBottomBox);

        this->SetSizer(m_main_sizer);

        this->Layout();
        this->Fit();

        this->Center();
        // this->ShowModal();
    }
    ConfigsOverwriteConfirmNewDialog(wxWindow* parent)
        : DPIDialog(parent ? parent : nullptr, wxID_ANY, _L("Import exception"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
    {
        this->SetBackgroundColour(*wxWHITE);
        wxGetApp().UpdateDlgDarkUI(this);
        this->SetMinSize(wxSize(FromDIP(600), FromDIP(400)));
        wxBoxSizer* m_main_sizer = new wxBoxSizer(wxVERTICAL);

        //  add top
        wxBoxSizer* pSttSizer = new wxBoxSizer(wxHORIZONTAL);
        pSttSizer->SetMinSize(wxSize(FromDIP(537), FromDIP(27)));

        wxStaticText* pSttText = new wxStaticText(this, wxID_ANY, _L("There are preset files with the same name or other issues"),
                                                  wxDefaultPosition, wxDefaultSize, wxALIGN_CENTRE);
        pSttText->SetForegroundColour(wxColour("#FFFFFF"));
        //pSttText->SetBackgroundColour(wxColour("#FF0000"));
        pSttText->SetFont(Label::Body_12);
        pSttText->SetSize(wxSize(FromDIP(537), FromDIP(14)));
        pSttText->SetMinSize(wxSize(FromDIP(537), FromDIP(14)));
        pSttSizer->Add(pSttText, 0, wxEXPAND|wxALL, FromDIP(10));
        pSttSizer->Layout();
        m_main_sizer->Add(pSttSizer, 0, wxEXPAND|wxLEFT|wxRIGHT, FromDIP(21));

        //  mid panel
        //wxPanel* panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
        //panel->SetMinSize(wxSize(FromDIP(537), FromDIP(176)));
        //panel->SetBackgroundColour(wxColour("#36363A"));
        //m_main_sizer->Add(panel, 1, wxEXPAND | wxALL, 12);

        //wxBoxSizer* panel_sizer = new wxBoxSizer(wxVERTICAL);
        //m_panel_sizer           = panel_sizer;
        //panel->SetSizer(panel_sizer);

        wxPanel* panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                     wxTAB_TRAVERSAL | wxBORDER_SIMPLE | wxBG_STYLE_COLOUR);

        panel->SetMinSize(wxSize(FromDIP(558), FromDIP(28)));
        panel->SetBackgroundColour(wxColour("#5B5B5E"));
        wxBoxSizer* panelBoxSizer = new wxBoxSizer(wxHORIZONTAL);
        wxStaticText* sttFile       = new wxStaticText(panel, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
        m_sttFile                   = sttFile;
        sttFile->SetMinSize(wxSize(FromDIP(558), FromDIP(26)));
        sttFile->SetFont(Label::Body_12);
        sttFile->SetForegroundColour(wxColour("#FFFFFF"));
        panelBoxSizer->Add(sttFile, 0, wxLEFT|wxTOP, FromDIP(8));
        panel->SetSizer(panelBoxSizer);
        m_main_sizer->Add(panel, 0, wxLEFT, FromDIP(21));

        panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxBORDER_SIMPLE | wxBG_STYLE_COLOUR);
        panel->SetMinSize(wxSize(FromDIP(558), FromDIP(232)));
        panel->SetBackgroundColour(wxColour("#5B5B5E"));
        panelBoxSizer  = new wxBoxSizer(wxHORIZONTAL);
        wxScrolledWindow* scrolledWindow = new wxScrolledWindow(panel, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL|wxBORDER_SIMPLE);
        m_scrolledWindow                 = scrolledWindow;
        scrolledWindow->SetMinSize(wxSize(FromDIP(558), FromDIP(232)));
        scrolledWindow->SetBackgroundColour(wxColour("#4B4B4D"));
        scrolledWindow->SetScrollRate(5, 5);
        wxBoxSizer* sizer_body = new wxBoxSizer(wxVERTICAL);
        m_scrolledWindowSizer  = sizer_body;
        
        scrolledWindow->SetSizer(sizer_body);
        panelBoxSizer->Add(scrolledWindow);
        panel->SetSizer(panelBoxSizer);
        m_main_sizer->Add(panel, 0, wxLEFT, FromDIP(21));

        //  add bottom button
        wxBoxSizer* pBottomBox = new wxBoxSizer(wxHORIZONTAL);
        pBottomBox->SetMinSize(wxSize(FromDIP(537), FromDIP(42)));
        pBottomBox->Add(0, 0, 1, wxEXPAND, 5);
        wxButton* pBtnCreateCopy = new wxButton(this, wxID_ANY, _L("Create Copy"), wxDefaultPosition, wxDefaultSize, wxLeft | wxBORDER_NONE);
        pBtnCreateCopy->SetFont(Label::Body_12);
        pBtnCreateCopy->SetSize(wxSize(FromDIP(128), FromDIP(32)));
        pBtnCreateCopy->SetMinSize(wxSize(FromDIP(128), FromDIP(32)));
        pBtnCreateCopy->SetForegroundColour(wxColour("#FFFFFF"));
        pBtnCreateCopy->SetBackgroundColour(wxColour("#18CC5C"));
        pBtnCreateCopy->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& e) {
            m_nClickedButtonValue = 4;
            EndModal(wxID_OK);
        });
        pBottomBox->Add(pBtnCreateCopy, 0, wxEXPAND | wxALL, FromDIP(5));
        wxButton* pBtnOverride = new wxButton(this, wxID_ANY, _L("Override"), wxDefaultPosition, wxDefaultSize, wxLeft | wxBORDER_NONE);
        pBtnOverride->SetFont(Label::Body_12);
        pBtnOverride->SetSize(wxSize(FromDIP(128), FromDIP(32)));
        pBtnOverride->SetMinSize(wxSize(FromDIP(128), FromDIP(32)));
        pBtnOverride->SetForegroundColour(wxColour("#FFFFFF"));
        pBtnOverride->SetBackgroundColour(wxColour("#6E6E72"));
        pBtnOverride->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& e) {
            m_nClickedButtonValue = 1;
            EndModal(wxID_OK);
        });
        pBottomBox->Add(pBtnOverride, 0, wxEXPAND | wxALL, FromDIP(5));
        pBottomBox->Add(0, 0, 1, wxEXPAND, FromDIP(5));
        m_main_sizer->Add(pBottomBox, 0, wxTOP, FromDIP(15));

        this->SetSizer(m_main_sizer);

        this->Layout();
        this->Fit();

        this->Center();
 
    }

    void showMiltiFile(const std::list<PresetBundle::STOverrideConfirmFile*>& lstOverrideConfim) {
        for (auto iter = lstOverrideConfim.begin(); iter != lstOverrideConfim.end(); iter++) {
            if (iter != lstOverrideConfim.begin())
                break;
            PresetBundle::STOverrideConfirmFile* pConfirmFile = *iter;
            m_sttFile->SetLabelText(_L("File") + ":" + from_u8(pConfirmFile->fileName));
            int           index = 0;
            for (auto item : pConfirmFile->lstPrinterPreset) {
                wxBoxSizer*   boxSizer = new wxBoxSizer(wxHORIZONTAL);
                wxPanel*    panel    = nullptr;
                if (index++ == 0)
                    panel = createLineData(m_scrolledWindow, _L("Printer with the same name:"), from_u8(item));
                else
                    panel = createLineData(m_scrolledWindow, "", from_u8(item));
                boxSizer->Add(panel);
                m_scrolledWindowSizer->Add(boxSizer);
            }
            if (pConfirmFile->lstPrinterPreset.size() == 0) {
                wxBoxSizer* boxSizer = new wxBoxSizer(wxHORIZONTAL);
                wxPanel*    panel    = createLineData(m_scrolledWindow, _L("Printer with the same name:"), _L("None"));
                boxSizer->Add(panel);
                m_scrolledWindowSizer->Add(boxSizer);
            }

            index = 0;
            for (auto item : pConfirmFile->lstFilamentPreset) {
                wxBoxSizer* boxSizer = new wxBoxSizer(wxHORIZONTAL);
                wxPanel*    panel    = nullptr;
                if (index++ == 0)
                    panel = createLineData(m_scrolledWindow, _L("Filament with the same name:"), from_u8(item));
                else
                    panel = addLineData(m_scrolledWindow, "", from_u8(item));
                boxSizer->Add(panel);
                m_scrolledWindowSizer->Add(boxSizer);
            }
            if (pConfirmFile->lstFilamentPreset.size() == 0) {
                wxBoxSizer* boxSizer = new wxBoxSizer(wxHORIZONTAL);
                wxPanel*    panel    = createLineData(m_scrolledWindow, _L("Filament with the same name:"), _L("None"));
                boxSizer->Add(panel);
                m_scrolledWindowSizer->Add(boxSizer);
            }

            index = 0;
            for (auto item : pConfirmFile->lstProcessPreset) {
                wxBoxSizer* boxSizer = new wxBoxSizer(wxHORIZONTAL);
                wxPanel*    panel    = nullptr;
                if (index++ == 0)
                    panel = createLineData(m_scrolledWindow, _L("Process with the same name:"), from_u8(item));
                else
                    panel = addLineData(m_scrolledWindow, "", from_u8(item));
                boxSizer->Add(panel);
                m_scrolledWindowSizer->Add(boxSizer);
            }
            if (pConfirmFile->lstProcessPreset.size() == 0) {
                wxBoxSizer* boxSizer = new wxBoxSizer(wxHORIZONTAL);
                wxPanel*    panel    = createLineData(m_scrolledWindow, _L("Process with the same name:"), _L("None"));
                boxSizer->Add(panel);
                m_scrolledWindowSizer->Add(boxSizer);
            }
        }
        if (this->ShowModal() == wxID_CANCEL) {
            m_nClickedButtonValue = -1;
        }
    }

    int getClickedButtonValue() { return m_nClickedButtonValue; }

private:
    wxPanel* createLineData(wxWindow* parent, wxString title, wxString fileName) { 
        wxPanel* panel = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                     wxTAB_TRAVERSAL | wxBG_STYLE_COLOUR);

        panel->SetMinSize(wxSize(FromDIP(536), FromDIP(26)));
        panel->SetBackgroundColour(wxColour("#4B4B4D"));
        wxBoxSizer*   panelBoxSizer = new wxBoxSizer(wxHORIZONTAL);
        wxStaticText* sttTitle      = new wxStaticText(panel, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
        sttTitle->SetMinSize(wxSize(FromDIP(100), FromDIP(14)));
        sttTitle->SetFont(Label::Body_12);
        sttTitle->SetForegroundColour(wxColour("#FD265A"));
        panelBoxSizer->Add(sttTitle, 0, wxLEFT | wxTOP, FromDIP(8));
        wxStaticText* sttFile = new wxStaticText(panel, wxID_ANY, fileName, wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
        sttFile->SetMinSize(wxSize(FromDIP(280), FromDIP(14)));
        sttFile->SetFont(Label::Body_12);
        sttFile->SetForegroundColour(wxColour("#FFFFFF"));
        panelBoxSizer->Add(sttFile, 0, wxLEFT | wxTOP, FromDIP(8));
        panel->SetSizer(panelBoxSizer);

        return panel;
    }
    wxPanel* addLineData(wxWindow* parent, wxString title, wxString fileName)
    {
        wxPanel* panel = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxBG_STYLE_COLOUR);

        panel->SetMinSize(wxSize(FromDIP(536), FromDIP(16)));
        panel->SetBackgroundColour(wxColour("#4B4B4D"));
        wxBoxSizer*   panelBoxSizer = new wxBoxSizer(wxHORIZONTAL);
        wxStaticText* sttTitle      = new wxStaticText(panel, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
        sttTitle->SetMinSize(wxSize(FromDIP(100), FromDIP(14)));
        sttTitle->SetFont(Label::Body_12);
        sttTitle->SetForegroundColour(wxColour("#FD265A"));
        panelBoxSizer->Add(sttTitle, 0, wxLEFT, FromDIP(8));
        wxStaticText* sttFile = new wxStaticText(panel, wxID_ANY, fileName, wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
        sttFile->SetMinSize(wxSize(FromDIP(280), FromDIP(14)));
        sttFile->SetFont(Label::Body_12);
        sttFile->SetForegroundColour(wxColour("#FFFFFF"));
        panelBoxSizer->Add(sttFile, 0, wxLEFT, FromDIP(8));
        panel->SetSizer(panelBoxSizer);

        return panel;
    }

private:
    void on_dpi_changed(const wxRect& suggested_rect) override { Layout(); }
    int  m_nClickedButtonValue = 0;
    wxStaticText*     m_sttFile                  = nullptr;
    wxScrolledWindow* m_scrolledWindow          = nullptr;
    wxBoxSizer*       m_scrolledWindowSizer      = nullptr;
};

void MainFrame::export_config(const wxString& export_type)
{
    ExportConfigsDialog export_configs_dlg(nullptr, export_type);
    export_configs_dlg.ShowModal();
    return; 

    // Generate a cummulative configuration for the selected print, filaments and printer.
    wxDirDialog dlg(this, _L("Choose a directory"),
        from_u8(!m_last_config.IsEmpty() ? get_dir_name(m_last_config) : wxGetApp().app_config->get_last_dir()), wxDD_DEFAULT_STYLE | wxDD_DIR_MUST_EXIST);
    wxString path;
    if (dlg.ShowModal() == wxID_OK)
        path = dlg.GetPath();
    if (!path.IsEmpty()) {
        // Export the config bundle.
        wxGetApp().app_config->update_config_dir(into_u8(path));
        try {
            auto files = wxGetApp().preset_bundle->export_current_configs(into_u8(path), [this](std::string const & name) {
                    ConfigsOverwriteConfirmDialog dlg(this, from_u8(name), true);
                    int res = dlg.ShowModal();
                    int ids[]{wxID_NO, wxID_YES, wxID_NOTOALL, wxID_YESTOALL};
                    return std::find(ids, ids + 4, res) - ids;
            }, false);
            if (!files.empty())
                m_last_config = from_u8(files.back());
            MessageDialog dlg(this, wxString::Format(_L_PLURAL("There is %d config exported. (Only non-system configs)",
                "There are %d configs exported. (Only non-system configs)", files.size()), files.size()),
                              _L("Export result"), wxOK);
            dlg.ShowModal();
        } catch (const std::exception &ex) {
            show_error(this, ex.what());
        }
    }
}
void MainFrame::export_presets()
{
    ExportConfigsDialog* pExport_configs_dlg  = new ExportConfigsDialog(nullptr, 1);
    pExport_configs_dlg->exportPresets();
    delete pExport_configs_dlg;
}

// Load a config file containing a Print, Filament & Printer preset.
void MainFrame::load_config_file()
{
    //BBS do not load config file
 //   if (!wxGetApp().check_and_save_current_preset_changes(_L("Loading profile file"), "", false))
 //       return;
    wxFileDialog dlg(this, _L("Select profile to load:"),
        !m_last_config.IsEmpty() ? get_dir_name(m_last_config) : wxGetApp().app_config->get_last_dir(),
        "config.json", "Config files (*.json;*.zip;*.creality_printer;*.creality_filament)|*.json;*.zip;*.creality_printer;*.creality_filament", wxFD_OPEN | wxFD_MULTIPLE | wxFD_FILE_MUST_EXIST);
     wxArrayString files;
    if (dlg.ShowModal() != wxID_OK)
        return;
    dlg.GetPaths(files);
    
    // Fire import_preset analytics event when user selects preset files and clicks OK
    if (!files.empty()) {
        wxGetApp().plater()->import_preset_event("");
    }
    
    std::vector<std::string> cfiles;
    for (auto file : files) {
        cfiles.push_back(into_u8(file));
        m_last_config = file;
    }

    std::vector<std::string>        vtNewDataFile;
    std::shared_ptr<LoadOldPresets> spLoadOldPresets = std::make_shared<LoadOldPresets>();
    spLoadOldPresets->setOverrideConfirmCb([this](const std::list<PresetBundle::STOverrideConfirmFile*>& lstOverrideConfirm) -> int {
        ConfigsOverwriteConfirmNewDialog dlg(nullptr);
        dlg.showMiltiFile(lstOverrideConfirm);
        return dlg.getClickedButtonValue();
    });
    for (auto iter = cfiles.begin(); iter != cfiles.end();) {
        if (!spLoadOldPresets->loadPresets(*iter)){
            if (spLoadOldPresets->getLastError().code == "-1") {
            } else {
                vtNewDataFile.push_back(*iter);
            }
            iter = cfiles.erase(iter);
        } else {
            iter++;
        }
    }
    
    bool update = false;
    /*wxGetApp().preset_bundle->import_presets(
        cfiles,
        [this](std::string const& name) {
            ConfigsOverwriteConfirmNewDialog dlg(nullptr, from_u8(name));
            dlg.ShowModal();
            return dlg.getClickedButtonValue();
            /*
            ConfigsOverwriteConfirmDialog dlg(this, from_u8(name), false);
            int           res = dlg.ShowModal();
            int           ids[]{wxID_NO, wxID_YES, wxID_NOTOALL, wxID_YESTOALL};
            return std::find(ids, ids + 4, res) - ids;
            */
        /*},
        ForwardCompatibilitySubstitutionRule::Enable);*/
    wxGetApp().preset_bundle->import_presets_multifile(
        vtNewDataFile,
        [this](const std::list<PresetBundle::STOverrideConfirmFile*>& lstOverrideConfirm) -> int {
            ConfigsOverwriteConfirmNewDialog dlg(nullptr);
            dlg.showMiltiFile(lstOverrideConfirm);
            return dlg.getClickedButtonValue();
        },
        ForwardCompatibilitySubstitutionRule::Enable);
    if (!vtNewDataFile.empty()) {
        wxGetApp().app_config->update_config_dir(get_dir_name(vtNewDataFile.back()));
        wxGetApp().load_current_presets();
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " presets has been import,and size is" << vtNewDataFile.size();
        NetworkAgent* agent = wxGetApp().getAgent();
        if (agent) {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " user is: " << agent->get_user_id();
        }
    }
    cfiles.insert(cfiles.begin(), vtNewDataFile.begin(), vtNewDataFile.end());
    wxGetApp().preset_bundle->update_compatible(PresetSelectCompatibleType::Always);
    update_side_preset_ui();
    auto msg = wxString::Format(_L_PLURAL("There is %d config imported. (Only non-system and compatible configs)",
        "There are %d configs imported. (Only non-system and compatible configs)", cfiles.size()), cfiles.size());
    if(cfiles.empty())
        msg += _L("\nHint: Make sure you have added the corresponding printer before importing the configs.");
    MessageDialog dlg2(this,msg ,
                        _L("Import result"), wxOK);
    dlg2.ShowModal();
}

void MainFrame::loadOldPresetsFromFolder()
{
    std::string userDataDir = wxStandardPaths::Get().GetUserDataDir().ToUTF8().data();
    std::string  oldPresetsFolder           = userDataDir + "/Creative3D/5.0/server_0/orca/user/parampack";
    std::shared_ptr<LoadOldPresetsFromFolder> spLoadOldPresetsFromFolder = std::make_shared<LoadOldPresetsFromFolder>();
    spLoadOldPresetsFromFolder->setOverrideConfirmCb(
        [this](const std::list<PresetBundle::STOverrideConfirmFile*>& lstOverrideConfirm) -> int {
        ConfigsOverwriteConfirmNewDialog dlg(nullptr);
        dlg.showMiltiFile(lstOverrideConfirm);
        return dlg.getClickedButtonValue();
    });
    spLoadOldPresetsFromFolder->loadPresets(oldPresetsFolder);
    size_t loadFileSize = spLoadOldPresetsFromFolder->getLoadFileSize();
    if (loadFileSize == 0) {
        oldPresetsFolder = userDataDir + "/Creative3D/5.0/server_1/orca/user/parampack";
        spLoadOldPresetsFromFolder->loadPresets(oldPresetsFolder);
        loadFileSize = spLoadOldPresetsFromFolder->getLoadFileSize();
    }

    auto msg = wxString::Format(_L_PLURAL("There is %d config imported. (Only non-system and compatible configs)",
                                          "There are %d configs imported. (Only non-system and compatible configs)", loadFileSize),
                                loadFileSize);
    if (loadFileSize == 0)
        msg += _L("\nHint: Make sure you have added the corresponding printer before importing the configs.");
    MessageDialog dlg2(this, msg, _L("Import result"), wxOK);
    dlg2.ShowModal();
    wxGetApp().app_config->set("hasImoport5xPreset", "1");
}

void MainFrame::checkHaveOldPresetsNeedLoad()
{
    std::string hasImoport5xPreset = wxGetApp().app_config->get("hasImoport5xPreset");
    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " hasImoport5xPreset=" << hasImoport5xPreset;
    if (hasImoport5xPreset == "1")
        return;
    std::string userDataDir      = wxStandardPaths::Get().GetUserDataDir().ToUTF8().data();
    std::string oldPresetsFolder = userDataDir + "/Creative3D/5.0/server_0/orca/user/parampack";
    if (!LoadOldPresetsFromFolder::hasOldPresets(oldPresetsFolder))
        return;

    wxString      msg(_L("Do you want to migrate user presets from version 5.x?"));
    MessageDialog dlg(this, msg, _L(""), wxYES|wxNO);
    if (dlg.ShowModal() == wxID_YES) {
        loadOldPresetsFromFolder();
    }
    wxGetApp().app_config->set("hasImoport5xPreset", "1");
}

// Load a config file containing a Print, Filament & Printer preset from command line.
bool MainFrame::load_config_file(const std::string &path)
{
    try {
        ConfigSubstitutions config_substitutions = wxGetApp().preset_bundle->load_config_file(path, ForwardCompatibilitySubstitutionRule::Enable);
        if (!config_substitutions.empty())
            show_substitutions_info(config_substitutions, path);
    } catch (const std::exception &ex) {
        show_error(this, ex.what());
        return false;
    }
    wxGetApp().load_current_presets();
    return true;
}

//BBS: export current config bundle as BBL default reference
//void MainFrame::export_current_configbundle()
//{
    // BBS do not export profile
   // if (!wxGetApp().check_and_save_current_preset_changes(_L("Exporting current profile bundle"),
   //     _L("Some presets are modified and the unsaved changes will not be exported into profile bundle."), false, true))
   //     return;

   // // validate current configuration in case it's dirty
   // auto err = wxGetApp().preset_bundle->full_config().validate();
   // if (! err.empty()) {
   //     show_error(this, err);
   //     return;
   // }
   // // Ask user for a file name.
   // wxFileDialog dlg(this, _L("Save BBL Default bundle as:"),
   //     !m_last_config.IsEmpty() ? get_dir_name(m_last_config) : wxGetApp().app_config->get_last_dir(),
   //     "BBL_config_bundle.ini",
   //     file_wildcards(FT_INI), wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
   // wxString file;
   // if (dlg.ShowModal() == wxID_OK)
   //     file = dlg.GetPath();
   // if (!file.IsEmpty()) {
   //     // Export the config bundle.
   //     wxGetApp().app_config->update_config_dir(get_dir_name(file));
   //     try {
   //         wxGetApp().preset_bundle->export_current_configbundle(file.ToUTF8().data());
   //     } catch (const std::exception &ex) {
			//show_error(this, ex.what());
   //     }
   // }
//}

//BBS: export all the system preset configs to seperate files
/*void MainFrame::export_system_configs()
{
    // Ask user for a file name.
    wxDirDialog dlg(this, _L("choose a directory"),
        !m_last_config.IsEmpty() ? get_dir_name(m_last_config) : wxGetApp().app_config->get_last_dir(), wxDD_DEFAULT_STYLE | wxDD_DIR_MUST_EXIST);
    wxString path;
    if (dlg.ShowModal() == wxID_OK)
        path = dlg.GetPath();
    if (!path.IsEmpty()) {
        // Export the config bundle.
        wxGetApp().app_config->update_config_dir(path.ToStdString());
        try {
            wxGetApp().preset_bundle->export_system_configs(path.ToUTF8().data());
        } catch (const std::exception &ex) {
            show_error(this, ex.what());
        }
    }
}*/

//void MainFrame::export_configbundle(bool export_physical_printers /*= false*/)
//{
////    ; //BBS do not export config bundle
//}

// Loading a config bundle with an external file name used to be used
// to auto - install a config bundle on a fresh user account,
// but that behavior was not documented and likely buggy.
//void MainFrame::load_configbundle(wxString file/* = wxEmptyString, const bool reset_user_profile*/)
//{
//    ; //BBS do not import config bundle
//}

// Load a provied DynamicConfig into the Print / Filament / Printer tabs, thus modifying the active preset.
// Also update the plater with the new presets.
void MainFrame::load_config(const DynamicPrintConfig& config)
{
	PrinterTechnology printer_technology = wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology();
	const auto       *opt_printer_technology = config.option<ConfigOptionEnum<PrinterTechnology>>("printer_technology");
	if (opt_printer_technology != nullptr && opt_printer_technology->value != printer_technology) {
		printer_technology = opt_printer_technology->value;
		this->plater()->set_printer_technology(printer_technology);
	}
#if 0
	for (auto tab : wxGetApp().tabs_list)
		if (tab->supports_printer_technology(printer_technology)) {
			if (tab->type() == Slic3r::Preset::TYPE_PRINTER)
				static_cast<TabPrinter*>(tab)->update_pages();
			tab->load_config(config);
		}
    if (m_plater)
        m_plater->on_config_change(config);
#else
	// Load the currently selected preset into the GUI, update the preset selection box.
    //FIXME this is not quite safe for multi-extruder printers,
    // as the number of extruders is not adjusted for the vector values.
    // (see PresetBundle::update_multi_material_filament_presets())
    // Better to call PresetBundle::load_config() instead?
    for (auto tab : wxGetApp().tabs_list)
        if (tab->supports_printer_technology(printer_technology)) {
            // Only apply keys, which are present in the tab's config. Ignore the other keys.
			for (const std::string &opt_key : tab->get_config()->diff(config))
				// Ignore print_settings_id, printer_settings_id, filament_settings_id etc.
				if (! boost::algorithm::ends_with(opt_key, "_settings_id"))
					tab->get_config()->option(opt_key)->set(config.option(opt_key));
        }

    wxGetApp().load_current_presets();
#endif
}

//BBS: GUI refactor
void MainFrame::select_tab(wxPanel* panel)
{
    if (!panel)
        return;
    if (panel == m_param_panel) {
        panel = m_plater;
    } else if (dynamic_cast<ParamsPanel*>(panel)) {
        wxGetApp().params_dialog()->Popup();
        return;
    }
    int page_idx = m_tabpanel->FindPage(panel);
    if (page_idx == tp3DEditor && m_tabpanel->GetSelection() == tpPreview)
        return;
    //BBS GUI refactor: remove unused layout new/dlg
    /*if (page_idx != wxNOT_FOUND && m_layout == ESettingsLayout::Dlg)
        page_idx++;*/
    select_tab(size_t(page_idx));
}

//BBS
void MainFrame::jump_to_monitor(std::string dev_id)
{
    //if(!m_monitor)
    //    return;
    //m_tabpanel->SetSelection(tpMonitor);
    //((MonitorPanel*)m_monitor)->select_machine(dev_id);
}

void MainFrame::jump_to_multipage()
{
    //if(!m_multi_machine)
    //    return;
    //m_tabpanel->SetSelection(tpMultiDevice);
    //((MultiMachinePage*)m_multi_machine)->jump_to_send_page();
}


//BBS GUI refactor: remove unused layout new/dlg
void MainFrame::select_tab(size_t tab/* = size_t(-1)*/)
{
    //bool tabpanel_was_hidden = false;

    // Controls on page are created on active page of active tab now.
    // We should select/activate tab before its showing to avoid an UI-flickering
    auto select = [this, tab](bool was_hidden) {
        // when tab == -1, it means we should show the last selected tab
        //BBS GUI refactor: remove unused layout new/dlg
        //size_t new_selection = tab == (size_t)(-1) ? m_last_selected_tab : (m_layout == ESettingsLayout::Dlg && tab != 0) ? tab - 1 : tab;
        size_t new_selection = tab == (size_t)(-1) ? m_last_selected_tab : tab;
        if (tab == tpAICreation || tab == tpFilamentMgr) {
            wxWindow* view = tab == tpAICreation ? static_cast<wxWindow*>(m_ai_creation_view) : static_cast<wxWindow*>(m_filament_mgr_view);
            if (!view)
                return;
            const int page_idx = m_tabpanel->FindPage(view);
            if (page_idx == wxNOT_FOUND)
                return;
            new_selection = static_cast<size_t>(page_idx);
        }

        // A painter may veto this request until its data is published. PAGE_CHANGED
        // synchronizes the topbar from the actual page when navigation succeeds.
        if (m_tabpanel->GetSelection() != static_cast<int>(new_selection))
            m_tabpanel->SetSelection(new_selection);
#ifdef _MSW_DARK_MODE
        /*if (wxGetApp().tabs_as_menu()) {
            if (Tab* cur_tab = dynamic_cast<Tab*>(m_tabpanel->GetPage(new_selection)))
                update_marker_for_tabs_menu((m_layout == ESettingsLayout::Old ? m_menubar : m_settings_dialog.menubar()), cur_tab->title(), m_layout == ESettingsLayout::Old);
            else if (tab == 0 && m_layout == ESettingsLayout::Old)
                m_plater->get_current_canvas3D()->render();
        }*/
#endif
        if (tab == MainFrame::tp3DEditor && m_layout == ESettingsLayout::Old)
            m_plater->canvas3D()->render();
        else if (was_hidden) {
            Tab* cur_tab = dynamic_cast<Tab*>(m_tabpanel->GetPage(new_selection));
            if (cur_tab)
                cur_tab->OnActivate();
        }
    };

    select(false);

    if ((tab == MainFrame::tpOnlineModel || (tab == size_t(-1) && m_tabpanel->GetSelection() == (int) MainFrame::tpOnlineModel)))
        ensure_web_model_view_ready(m_webmodellibrary_view);
    if (m_ai_creation_view && m_tabpanel->GetCurrentPage() == m_ai_creation_view)
        ensure_web_model_view_ready(m_ai_creation_view);
}

void MainFrame::request_select_tab(TabPosition pos)
{
    wxCommandEvent* evt = new wxCommandEvent(EVT_SELECT_TAB);
    evt->SetInt(pos);
    wxQueueEvent(this, evt);
}

int MainFrame::get_calibration_curr_tab() {
    //if (m_calibration)
    //    return m_calibration->get_tabpanel()->GetSelection();
    return -1;
}

// Set a camera direction, zoom to all objects.
void MainFrame::select_view(const std::string& direction)
{
     if (m_plater)
         m_plater->select_view(direction);
}

// #ys_FIXME_to_delete
void MainFrame::on_presets_changed(SimpleEvent &event)
{
    auto *tab = dynamic_cast<Tab*>(event.GetEventObject());
    wxASSERT(tab != nullptr);
    if (tab == nullptr) {
        return;
    }

    // Update preset combo boxes(Print settings, Filament, Material, Printer) from their respective tabs.
    auto presets = tab->get_presets();
    if (m_plater != nullptr && presets != nullptr) {

        // FIXME: The preset type really should be a property of Tab instead
        Slic3r::Preset::Type preset_type = tab->type();
        if (preset_type == Slic3r::Preset::TYPE_INVALID) {
            wxASSERT(false);
            return;
        }

        m_plater->on_config_change(*tab->get_config());

        m_plater->sidebar().update_presets(preset_type);
    }
}

// #ys_FIXME_to_delete
void MainFrame::on_value_changed(wxCommandEvent& event)
{
    auto *tab = dynamic_cast<Tab*>(event.GetEventObject());
    wxASSERT(tab != nullptr);
    if (tab == nullptr)
        return;

    auto opt_key = event.GetString();
    if (m_plater) {
        m_plater->on_config_change(*tab->get_config()); // propagate config change events to the plater
        if (opt_key == "extruders_count") {
            auto value = event.GetInt();
            m_plater->on_filaments_change(value);
        }
    }
}

void MainFrame::on_config_changed(DynamicPrintConfig* config) const
{
    if (m_plater)
        m_plater->on_config_change(*config); // propagate config change events to the plater
}

void MainFrame::set_print_button_to_default(PrintSelectType select_type)
{
    if (select_type == PrintSelectType::ePrintPlate) {
        m_print_btn->SetLabel(_L("Print plate"));
        m_print_select = ePrintPlate;
        if (m_print_enable)
            m_print_enable = get_enable_print_status();
        m_print_btn->Enable(m_print_enable);
        this->Layout();
    } else if (select_type == PrintSelectType::eSendGcode) {
        m_print_btn->SetLabel(_L("Print"));
        m_print_select = eSendGcode;
        if (m_print_enable)
            m_print_enable = get_enable_print_status() && can_send_gcode();
        m_print_btn->Enable(m_print_enable);
        this->Layout();
    } else if (select_type == PrintSelectType::eExportGcode) {
        m_print_btn->SetLabel(_L("Export G-code file"));
        m_print_select = eExportGcode;
        if (m_print_enable)
            m_print_enable = get_enable_print_status() && can_send_gcode();
        m_print_btn->Enable(m_print_enable);
        this->Layout();
    } else {
        // unsupport
        return;
    }
}

void MainFrame::add_to_recent_projects(const wxString& filename)
{
    if (wxFileExists(filename))
    {
        m_recent_projects.AddFileToHistory(filename);
        std::vector<std::string> recent_projects;
        size_t count = m_recent_projects.GetCount();
        for (size_t i = 0; i < count; ++i)
        {
            recent_projects.push_back(into_u8(m_recent_projects.GetHistoryFile(i)));
        }
        wxGetApp().app_config->set_recent_projects(recent_projects);
        wxGetApp().app_config->set_project_times(m_recent_projects.GetFileOpenTimeVector());

        if (m_webview) {
            m_webview->SendRecentList(0);
        }

    }
}

std::wstring MainFrame::FileHistory::GetThumbnailUrl(int index) const
{
    if (m_thumbnails[index].empty()) return L"";
    std::wstringstream wss;
    wss << L"data:image/png;base64,";
    wss << wxBase64Encode(m_thumbnails[index].data(), m_thumbnails[index].size());
    return wss.str();
}

std::wstring MainFrame::FileHistory::GetFileOpenTime(int index) const
{
    if (m_file_open_time[index].empty()) return L"";

    std::wstring wide_from = boost::nowide::widen(m_file_open_time[index]);
    return wide_from;
}

static std::string getCurrentTime()
{
    auto now = std::chrono::system_clock::now();
    std::time_t now_time_t = std::chrono::system_clock::to_time_t(now);
    std::tm now_tm = *std::localtime(&now_time_t);
    std::stringstream ss;
    ss << std::put_time(&now_tm, "%Y.%m.%d %H:%M:%S");
    return ss.str();
}

void MainFrame::FileHistory::AddFileToHistory(const wxString &file)
{
    if (this->m_fileMaxFiles == 0)
        return;
    wxFileHistory::AddFileToHistory(file);
    if (m_load_called)
    {
        // Use the same disk cache logic as in LoadThumbnails().
        const std::string proj_path = into_u8(file);

        // Prepare cache directory under user data folder.
        const boost::filesystem::path cache_dir = boost::filesystem::path(Slic3r::data_dir()) / "thumbnail_cache";
        try { boost::filesystem::create_directories(cache_dir); } catch (...) {}

        auto md5_hex = [](const std::string &data) -> std::string {
            using boost::uuids::detail::md5;
            md5              hasher;
            md5::digest_type digest{};
            hasher.process_bytes(data.data(), data.size());
            hasher.get_digest(digest);
            std::string out;
            boost::algorithm::hex(digest, digest + std::size(digest), std::back_inserter(out));
            return out;
        };

        auto read_file = [](const boost::filesystem::path &p, std::string &out) -> bool {
            std::ifstream ifs(p.string(), std::ios::binary);
            if (!ifs) return false;
            ifs.seekg(0, std::ios::end);
            std::streamoff size = ifs.tellg();
            if (size <= 0) return false;
            out.resize(static_cast<size_t>(size));
            ifs.seekg(0, std::ios::beg);
            ifs.read(&out[0], size);
            return static_cast<bool>(ifs);
        };

        auto write_file = [](const boost::filesystem::path &p, const std::string &data) -> bool {
            std::ofstream ofs(p.string(), std::ios::binary | std::ios::trunc);
            if (!ofs) return false;
            ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
            return static_cast<bool>(ofs);
        };

        boost::system::error_code ec;
        std::time_t             mtime = boost::filesystem::last_write_time(proj_path, ec);
        if (ec) mtime = 0;
        const std::string key   = proj_path + "|" + std::to_string(static_cast<long long>(mtime));
        const std::string hash  = md5_hex(key);
        const auto        cpath = cache_dir / (hash + ".png");

        std::string thumbnail;
        if (!read_file(cpath, thumbnail) || thumbnail.empty()) {
            thumbnail = bbs_3mf_get_thumbnail(proj_path.c_str());
            if (!thumbnail.empty()) {
                write_file(cpath, thumbnail);
            }
        }

        m_thumbnails.push_front(std::move(thumbnail));
        m_file_open_time.push_front(getCurrentTime());
    }
    else
    {
        m_thumbnails.push_front("");
        m_file_open_time.push_front("");
    }
}

void MainFrame::FileHistory::RemoveFileFromHistory(size_t i)
{
    if (i >= m_thumbnails.size()) // FIX zero max
        return;
    wxFileHistory::RemoveFileFromHistory(i);
    m_thumbnails.erase(m_thumbnails.begin() + i);
    m_file_open_time.erase(m_file_open_time.begin() + i);
}

size_t MainFrame::FileHistory::FindFileInHistory(const wxString & file)
{
    return m_fileHistory.Index(file);
}

void MainFrame::FileHistory::LoadThumbnails()
{
    // Prepare cache directory under user data folder.
    const boost::filesystem::path cache_dir = boost::filesystem::path(Slic3r::data_dir()) / "thumbnail_cache";
    try { boost::filesystem::create_directories(cache_dir); } catch (...) {}

    // Helper lambdas for MD5, file IO.
    auto md5_hex = [](const std::string &data) -> std::string {
        using boost::uuids::detail::md5;
        md5              hasher;
        md5::digest_type digest{};
        hasher.process_bytes(data.data(), data.size());
        hasher.get_digest(digest);
        std::string out;
        boost::algorithm::hex(digest, digest + std::size(digest), std::back_inserter(out));
        return out; // 32 hex chars
    };

    auto read_file = [](const boost::filesystem::path &p, std::string &out) -> bool {
        std::ifstream ifs(p.string(), std::ios::binary);
        if (!ifs) return false;
        ifs.seekg(0, std::ios::end);
        std::streamoff size = ifs.tellg();
        if (size <= 0) return false;
        out.resize(static_cast<size_t>(size));
        ifs.seekg(0, std::ios::beg);
        ifs.read(&out[0], size);
        return static_cast<bool>(ifs);
    };

    auto write_file = [](const boost::filesystem::path &p, const std::string &data) -> bool {
        std::ofstream ofs(p.string(), std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        return static_cast<bool>(ofs);
    };

    tbb::parallel_for(tbb::blocked_range<size_t>(0, GetCount()), [this, cache_dir, md5_hex, read_file, write_file](tbb::blocked_range<size_t> range) {
        for (size_t i = range.begin(); i < range.end(); ++i) {
            const std::string proj_path = into_u8(GetHistoryFile(i));
            // Build cache key using path + last write time.
            boost::system::error_code ec;
            std::time_t             mtime = boost::filesystem::last_write_time(proj_path, ec);
            if (ec) mtime = 0; // fallback
            const std::string key     = proj_path + "|" + std::to_string(static_cast<long long>(mtime));
            const std::string hash    = md5_hex(key);
            const auto        cpath   = cache_dir / (hash + ".png");

            std::string thumbnail;
            // Try cache first.
            if (!read_file(cpath, thumbnail) || thumbnail.empty()) {
                thumbnail = bbs_3mf_get_thumbnail(proj_path.c_str());
                if (!thumbnail.empty()) {
                    // Best-effort write to cache.
                    write_file(cpath, thumbnail);
                }
            }

            if (!thumbnail.empty()) {
                m_thumbnails[i] = std::move(thumbnail);
            }
        }
    });

    std::vector<std::string> recent_project_times = wxGetApp().app_config->get_projects_open_time();
    //std::reverse(recent_project_times.begin(), recent_project_times.end());
    for (int j = 0; j < recent_project_times.size(); j++)
    {
        if (j < m_file_open_time.size()) {
            m_file_open_time[j] = recent_project_times[j];        
        } else {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " m_file_open_time size is " << m_file_open_time.size() << ";recent_project_times size is "
                                     << recent_project_times.size();
            boost::log::core::get()->flush();
            break;
        }
    }

    m_load_called = true;
}

inline void MainFrame::FileHistory::SetMaxFiles(int max)
{
    m_fileMaxFiles  = max;
    size_t numFiles = m_fileHistory.size();
    while (numFiles > m_fileMaxFiles)
        RemoveFileFromHistory(--numFiles);
}

std::deque<std::string> MainFrame::FileHistory::GetFileOpenTimeVector()
{
    return this->m_file_open_time;
}

void MainFrame::get_recent_projects(boost::property_tree::wptree &tree, int images)
{
    for (size_t i = 0; i < m_recent_projects.GetCount(); ++i) {
        boost::property_tree::wptree item;
        std::wstring proj = m_recent_projects.GetHistoryFile(i).ToStdWstring();
        item.put(L"project_name", proj.substr(proj.find_last_of(L"/\\") + 1));
        item.put(L"path", proj);
        boost::system::error_code ec;
        std::time_t t = boost::filesystem::last_write_time(proj, ec);
        if (!ec) {
            //std::wstring time = wxDateTime(t).FormatISOCombined(' ').ToStdWstring();
            std::wstring time =  m_recent_projects.GetFileOpenTime(i);
            item.put(L"time", time);
            if (i <= images) {
                auto thumbnail = m_recent_projects.GetThumbnailUrl(i);
                if (!thumbnail.empty()) item.put(L"image", thumbnail);
            }
        } else {
            item.put(L"time", _L("File is missing"));
        }
        tree.push_back({L"", item});
    }
}

void MainFrame::open_recent_project(size_t file_id, wxString const & filename)
{
    if (file_id == size_t(-1)) {
        file_id = m_recent_projects.FindFileInHistory(filename);
    }
    if (wxFileExists(filename)) {
        CallAfter([this, filename] {
            if (wxGetApp().can_load_project())
                m_plater->load_project(filename);
        });
    }
    else
    {
        MessageDialog msg(this, _L("The project is no longer available. Do you want to delete it from the history list?"), _L("Error"),
                          wxYES_NO | wxYES_DEFAULT);
        if (msg.ShowModal() == wxID_YES)
        {
            m_recent_projects.RemoveFileFromHistory(file_id);
            std::vector<std::string> recent_projects;
            size_t count = m_recent_projects.GetCount();
            for (size_t i = 0; i < count; ++i)
            {
                recent_projects.push_back(into_u8(m_recent_projects.GetHistoryFile(i)));
            }
            wxGetApp().app_config->set_recent_projects(recent_projects);
            wxGetApp().app_config->set_project_times(m_recent_projects.GetFileOpenTimeVector());
            m_webview->SendRecentList(-1);
        }
    }
}

void MainFrame::remove_recent_project(size_t file_id, wxString const &filename)
{
    if (file_id == size_t(-1)) {
        if (filename.IsEmpty())
            while (m_recent_projects.GetCount() > 0)
                m_recent_projects.RemoveFileFromHistory(0);
        else
            file_id = m_recent_projects.FindFileInHistory(filename);
    }
    if (file_id != size_t(-1))
        m_recent_projects.RemoveFileFromHistory(file_id);
    std::vector<std::string> recent_projects;
    size_t count = m_recent_projects.GetCount();
    for (size_t i = 0; i < count; ++i)
    {
        recent_projects.push_back(into_u8(m_recent_projects.GetHistoryFile(i)));
    }
    wxGetApp().app_config->set_recent_projects(recent_projects);
    wxGetApp().app_config->set_project_times(m_recent_projects.GetFileOpenTimeVector());
    m_webview->SendRecentList(-1);
}

void MainFrame::load_url(wxString url)
{
    BOOST_LOG_TRIVIAL(trace) << "load_url:" << url;
    auto evt = new wxCommandEvent(EVT_LOAD_URL, this->GetId());
    evt->SetString(url);
    wxQueueEvent(this, evt);
}

void MainFrame::load_printer_url(wxString url, wxString apikey)
{
    BOOST_LOG_TRIVIAL(trace) << "load_printer_url:" << url;
    auto evt = new LoadPrinterViewEvent(EVT_LOAD_PRINTER_URL, this->GetId());
    evt->SetString(url);
    evt->SetAPIkey(apikey);
    wxQueueEvent(this, evt);
}

void MainFrame::load_printer_url()
{
    PresetBundle &preset_bundle = *wxGetApp().preset_bundle;
    if (preset_bundle.use_bbl_device_tab())
        return;

    auto     cfg = preset_bundle.printers.get_edited_preset().config;
    wxString url = cfg.opt_string("print_host_webui").empty() ? cfg.opt_string("print_host") : cfg.opt_string("print_host_webui");
    wxString apikey;
    const auto host_type = cfg.option<ConfigOptionEnum<PrintHostType>>("host_type")->value;
    if (cfg.has("printhost_apikey") && (host_type == htPrusaLink || host_type == htPrusaConnect))
        apikey = cfg.opt_string("printhost_apikey");
    if (!url.empty()) {
        if (!url.Lower().starts_with("http"))
            url = wxString::Format("http://%s", url);

        load_printer_url(url, apikey);
    }
}

bool MainFrame::is_printer_view() const { return m_tabpanel->GetSelection() == TabPosition::tpMonitor; }


void MainFrame::refresh_plugin_tips()
{
    //if (m_webview != nullptr)
    //    m_webview->ShowNetpluginTip();
}

void MainFrame::RunScript(wxString js)
{
    if (m_webview != nullptr)
        m_webview->RunScript(js);
}

// 刷新设备管理页（触发前端 refresh_all_device）
void MainFrame::refresh_device_page()
{
    if (m_printer_mgr_view) {
        m_printer_mgr_view->request_refresh_all_device();
    }
}

void MainFrame::technology_changed()
{
    // update menu titles
    PrinterTechnology pt = plater()->printer_technology();
    if (int id = m_menubar->FindMenu(pt == ptFFF ? _omitL("Material Settings") : _L("Filament Settings")); id != wxNOT_FOUND)
        m_menubar->SetMenuLabel(id, pt == ptSLA ? _omitL("Material Settings") : _L("Filament Settings"));
}

//
// Called after the Preferences dialog is closed and the program settings are saved.
// Update the UI based on the current preferences.
void MainFrame::update_ui_from_settings()
{
    if (m_plater)
        m_plater->update_ui_from_settings();
    for (auto tab: wxGetApp().tabs_list)
        tab->update_ui_from_settings();
}


void MainFrame::show_sync_dialog()
{
    SimpleEvent* evt = new SimpleEvent(EVT_SYNC_CLOUD_PRESET);
    wxQueueEvent(this, evt);
}

void MainFrame::update_side_preset_ui()
{
    // select last preset
    for (auto tab : wxGetApp().tabs_list) {
        tab->update_tab_ui();
        if (tab->type() == Preset::TYPE_PRINT) {
            static bool bFirstUpdate = true;
            if (bFirstUpdate) {
                bFirstUpdate           = false;
                std::string presetName = wxGetApp().preset_bundle->prints.get_selected_preset_name();
                if (wxGetApp().plater()->get_project_name() == _L("Untitled")) {
                    tab->select_preset(presetName);
                }
                CXCloudDataCenter::getInstance().setFirstSelectProcessPreset(false);
                BOOST_LOG_TRIVIAL(warning) << "SyncUserPresets MainFrame::update_side_preset_ui() FirstSelectProcessPreset=false";
            }
        };
    }

    if (wxGetApp().get_user().bLogin) {
        static bool bFirstUpdate = true;
        if (bFirstUpdate) {
            bFirstUpdate = false;
            if (wxGetApp().plater()->get_project_name() == _L("Untitled")) {
                m_plater->sidebar().updateLastFilement(wxGetApp().preset_bundle->lastFilamentPresets);
            }
        }
    }
    //BBS: update the preset
    m_plater->sidebar().update_presets(Preset::TYPE_PRINTER);
    m_plater->sidebar().update_presets(Preset::TYPE_FILAMENT);


    //take off multi machine
    //if(m_multi_machine){m_multi_machine->clear_page();}
}

void MainFrame::on_select_default_preset(SimpleEvent& evt)
{
    MessageDialog dialog(this,
                    _L("Do you want to synchronize your personal data from Bambu Cloud? \n"
                        "It contains the following information:\n"
                        "1. The Process presets\n"
                        "2. The Filament presets\n"
                        "3. The Printer presets"),
                    _L("Synchronization"),
                    wxCENTER |
                    wxYES_DEFAULT | wxYES_NO |
                    wxICON_INFORMATION);

    /* get setting list */
    NetworkAgent* agent = wxGetApp().getAgent();
    switch ( dialog.ShowModal() )
    {
        case wxID_YES: {
            wxGetApp().app_config->set_bool("sync_user_preset", true);
            wxGetApp().start_sync_user_preset(true);
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " sync_user_preset: true";
            break;
        }
        case wxID_NO:
            wxGetApp().app_config->set_bool("sync_user_preset", false);
            wxGetApp().stop_sync_user_preset();
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " sync_user_preset: false";
            break;
        default:
            break;
    }

    update_side_preset_ui();
}

std::string MainFrame::get_base_name(const wxString &full_name, const char *extension) const
{
    boost::filesystem::path filename = boost::filesystem::path(full_name.wx_str()).filename();
    if (extension != nullptr)
		filename = filename.replace_extension(extension);
    return filename.string();
}

std::string MainFrame::get_dir_name(const wxString &full_name) const
{
    return boost::filesystem::path(into_u8(full_name)).parent_path().string();
}


// ----------------------------------------------------------------------------
// SettingsDialog
// ----------------------------------------------------------------------------

SettingsDialog::SettingsDialog(MainFrame* mainframe)
:DPIDialog(NULL, wxID_ANY, wxString(SLIC3R_APP_NAME) + " - " + _L("Settings"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_FRAME_STYLE, "settings_dialog"),
//: DPIDialog(mainframe, wxID_ANY, wxString(SLIC3R_APP_NAME) + " - " + _L("Settings"), wxDefaultPosition, wxDefaultSize,
//        wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER | wxMINIMIZE_BOX | wxMAXIMIZE_BOX, "settings_dialog"),
    m_main_frame(mainframe)
{
    if (wxGetApp().is_gcode_viewer())
        return;

#if defined(__WXMSW__)
    // ys_FIXME! temporary workaround for correct font scaling
    // Because of from wxWidgets 3.1.3 auto rescaling is implemented for the Fonts,
    // From the very beginning set dialog font to the wxSYS_DEFAULT_GUI_FONT
    this->SetFont(wxSystemSettings::GetFont(wxSYS_DEFAULT_GUI_FONT));
#else
    this->SetFont(wxGetApp().normal_font());
    this->SetBackgroundColour(wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOW));
#endif // __WXMSW__

    // Load the icon either from the exe, or from the ico file.
#if _WIN32
    {
        TCHAR szExeFileName[MAX_PATH];
        GetModuleFileName(nullptr, szExeFileName, MAX_PATH);
        SetIcon(wxIcon(szExeFileName, wxBITMAP_TYPE_ICO));
    }
#else
    SetIcon(wxIcon(var(Slic3r::CxBuildInfo::getIconName() + "_128px.png"), wxBITMAP_TYPE_PNG));
#endif // _WIN32

    //just hide the Frame on closing
    this->Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& evt) { this->Hide(); });

#ifdef _MSW_DARK_MODE
    if (wxGetApp().tabs_as_menu()) {
        // menubar
        //m_menubar = new wxMenuBar();
        //add_tabs_as_menu(m_menubar, mainframe, this);
        //this->SetMenuBar(m_menubar);
    }
#endif

    // initialize layout
    auto sizer = new wxBoxSizer(wxVERTICAL);
    sizer->SetSizeHints(this);
    SetSizer(sizer);
    Fit();

    const wxSize min_size = wxSize(85 * em_unit(), 50 * em_unit());
#ifdef __APPLE__
    // Using SetMinSize() on Mac messes up the window position in some cases
    // cf. https://groups.google.com/forum/#!topic/wx-users/yUKPBBfXWO0
    SetSize(min_size);
#else
    SetMinSize(min_size);
    SetSize(GetMinSize());
#endif
    Layout();
}

void SettingsDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    if (wxGetApp().is_gcode_viewer())
        return;

    const int& em = em_unit();
    const wxSize& size = wxSize(85 * em, 50 * em);

    // BBS
    m_tabpanel->Rescale();

    // update Tabs
    for (auto tab : wxGetApp().tabs_list)
        tab->msw_rescale();

    SetMinSize(size);
    Fit();
    Refresh();
}

} // GUI
} // Slic3r
