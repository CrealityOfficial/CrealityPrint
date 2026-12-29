#ifndef slic3r_GUI_FilamentMgrView_hpp_
#define slic3r_GUI_FilamentMgrView_hpp_

#include <wx/panel.h>

class wxWebView;
class wxWebViewEvent;

namespace Slic3r { namespace GUI {

// Independent embedded browser; wxWindow/WebView operations stay on the UI thread.
class FilamentMgrView : public wxPanel
{
public:
    explicit FilamentMgrView(wxWindow* parent);
    ~FilamentMgrView() override;
    void reload();
    void sync_host_environment();
    void notify_tab_activated();

private:
    wxString start_url() const;
    void on_script_message(wxWebViewEvent& event);
    void on_loaded(wxWebViewEvent& event);
    void on_error(wxWebViewEvent& event);
    void on_navigating(wxWebViewEvent& event);

    wxWebView* m_browser {nullptr};
    wxString m_start_url;
    bool m_loaded {false};
    bool m_registered {false};
    bool m_development {false};
};

}} // namespace Slic3r::GUI
#endif
