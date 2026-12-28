#pragma once

namespace Slic3r {
namespace GUI {

constexpr int TOPBAR_HEIGHT_DIP = 38;
constexpr int TOPBAR_NAVIGATION_HEIGHT_DIP = TOPBAR_HEIGHT_DIP - 2 * 4;
constexpr int TOPBAR_NAVIGATION_GAP_DIP = 10;
constexpr int TOPBAR_BUTTON_GAP = 16;
constexpr int TOPBAR_TITLE_MIN_WIDTH = 56;

constexpr int TOPBAR_FILAMENT_MENU_SIZE_DIP = 30;

// Each narrower layout keeps the preceding reductions. Only compress the
// remaining page labels after the filament library has moved into its menu.
enum class TopbarLayout { Normal, NoFeedback, NoTitle, FilamentMenu, Compact, Overflow };

constexpr bool topbar_shows_feedback(TopbarLayout layout) { return layout == TopbarLayout::Normal; }
constexpr bool topbar_shows_title(TopbarLayout layout) { return layout <= TopbarLayout::NoFeedback; }
constexpr bool topbar_filament_menu(TopbarLayout layout) { return layout >= TopbarLayout::FilamentMenu; }

struct TopbarWidths {
    int normal = 0;
    int no_feedback = 0;
    int no_title = 0;
    int filament_menu = 0;
    int compact = 0;
    int overflow = 0;

    TopbarLayout layout_for(int available_width) const
    {
        if (available_width >= normal)
            return TopbarLayout::Normal;
        if (available_width >= no_feedback)
            return TopbarLayout::NoFeedback;
        if (available_width >= no_title)
            return TopbarLayout::NoTitle;
        if (available_width >= filament_menu)
            return TopbarLayout::FilamentMenu;
        return available_width >= compact ? TopbarLayout::Compact : TopbarLayout::Overflow;
    }
};

} // namespace GUI
} // namespace Slic3r
