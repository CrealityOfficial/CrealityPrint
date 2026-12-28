#ifndef slic3r_MacDarkMode_hpp_
#define slic3r_MacDarkMode_hpp_

#include <wx/event.h>

namespace Slic3r {
namespace GUI {

#if __APPLE__
extern bool mac_dark_mode();
void set_native_dialog_appearance(void* view, bool is_dark);
extern double mac_max_scaling_factor();
extern void set_miniaturizable(void * window);
void set_rounded_view_mask(void * view, double inset, double radius);
void set_rounded_dialog_window(void * view, double radius);
void set_panel_key_only_if_needed(void * view);
bool text_input_has_marked_text(void * view);
void use_overlay_text_scrollers(void * view);
int text_view_content_height(void * view);
bool text_view_has_vertical_overflow(void * view);
void WKWebView_evaluateJavaScript(void * web, wxString const & script, void (*callback)(wxString const &));
void WKWebView_setTransparentBackground(void * web);
void set_tag_when_enter_full_screen(bool isfullscreen);
void set_title_colour_after_set_title(void * window);
void initGestures(void * view,  wxEvtHandler * handler);
void openFolderForFile(wxString const & file);
#endif


} // namespace GUI
} // namespace Slic3r

#endif // MacDarkMode_h
