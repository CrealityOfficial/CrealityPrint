#include "../../src/slic3r/GUI/TopbarLayout.hpp"
#include "../../src/slic3r/GUI/PrepareToolbarLayout.hpp"
#include <algorithm>
#include <cstdlib>
#include <iostream>

using namespace Slic3r::GUI;

static void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

static void check_prepare_pages()
{
    static_assert(PreparePrinterLayout::image_side == 28 && PreparePrinterLayout::field_width == 183);
    static_assert(PreparePrinterLayout::width(8, 4) == 303, "Keep 4 DIP between the selector and Wi-Fi");
    require(prepare_toolbar_page({}, 32, 400, 24, 1).width == 0, "Empty toolbar leaves no clickable icons");
    require(prepare_toolbar_page({0, 36}, 32, 31, 0, 1).width == 31, "Even a narrow slot shows the visible portion");
    const std::vector<float> tools{0, 36, 72, 108, 144, 180};
    const auto first = prepare_toolbar_page(tools, 32, 117, 24, 0);
    const auto middle = prepare_toolbar_page(tools, 32, 117, 24, 1);
    const auto tail = prepare_toolbar_page(tools, 32, 117, 24, 2);
    require(first.width == 93 && first.width - tools[2] == 21, "Use the remaining 21 pixels for the next icon");
    require(middle.offset == tools[2] && middle.width == 69, "The partial icon is complete after paging");
    require(tail.offset == 119 && tail.width == 93, "The last page shows part of the preceding icon on the left");
    const auto narrow = prepare_toolbar_page({0, 36, 72}, 32, 48, 8, 1);
    require(narrow.count == 3 && narrow.offset == 36 && narrow.width == 32,
            "One tool still fits between reduced arrow lanes");

    // Seven tools fit per page. The eighth should not occupy a page by itself.
    const auto last = prepare_toolbar_page({0, 36, 72, 108, 144, 180, 216, 252}, 32, 272, 24, 1);
    require(last.count == 2 && last.offset == 36 && last.width == 248,
            "The last page reuses earlier tools to fill its available width");

    for (int percent : {100, 125, 150, 175, 200}) {
        const float scale = percent / 100.0f;
        const float icon = 32 * scale;
        const float gap = 4 * scale;
        const float lane = 24 * scale;
        const float separator = prepare_separator_width(scale, gap);
        const float line = std::round(scale);
        require(gap + (separator - line) / 2 == 8 * scale, "Each tool is 8 DIP from the group divider");
        std::vector<float> starts;
        float cursor = 0;
        for (int i = 0; i < 23; ++i) {
            if (i == 2 || i == 8 || i == 15 || i == 17)
                cursor += separator + gap;
            starts.push_back(cursor);
            cursor += icon + gap;
        }
        require(starts[1] - starts[0] == icon + 4 * scale, "Tools in a group stay 4 DIP apart");
        require(starts[2] - starts[1] == icon + 16 * scale + line, "Group spacing includes one thin divider");
        const float full = starts.back() + icon;
        require(prepare_toolbar_page(starts, icon, full, lane, 4).index == 0, "Widening restores the complete row");
        require(prepare_toolbar_page(starts, icon, full - 1, lane, 0).count == 2, "A partial icon moves to the next page");
        for (float width = icon + 2 * lane; width <= full; ++width) {
            const int pages = prepare_toolbar_page(starts, icon, width, lane, 0).count;
            size_t next_tool = 0;
            for (int i = 0; i < pages; ++i) {
                const auto page = prepare_toolbar_page(starts, icon, width, lane, i);
                const bool final_page = i + 1 == pages;
                const float arrows = (int(i != 0) + int(!final_page)) * lane;
                require(page.index == i && next_tool < starts.size(), "Each page adds at least one tool");
                require(page.width + arrows == width, "Fill the space between the paging buttons");
                const float end = page.offset + page.width;
                if (final_page)
                    require(end == full, "The row ends flush with the last tool");
                else
                    require(page.offset == starts[next_tool], "Start with the first tool not fully visible before");
                require(page.offset <= starts[next_tool] && end >= starts[next_tool] + icon,
                        "Every turn reveals a new complete tool");
                while (next_tool < starts.size() && starts[next_tool] + icon <= end)
                    ++next_tool;
            }
            require(next_tool == starts.size(), "All tools are reachable");
            require(prepare_toolbar_page(starts, icon, width, lane, pages).index == pages - 1,
                    "Resizing clamps the selected page");
        }
    }
}

static void check_topbar_layouts(const TopbarWidths& widths)
{
    struct Stage {
        TopbarLayout layout;
        int minimum;
        bool feedback;
        bool title;
        bool menu;
    };
    const Stage stages[] = {
        {TopbarLayout::Normal,       widths.normal,        true,  true,  false},
        {TopbarLayout::NoFeedback,   widths.no_feedback,   false, true,  false},
        {TopbarLayout::NoTitle,      widths.no_title,      false, false, false},
        {TopbarLayout::FilamentMenu, widths.filament_menu, false, false, true},
        {TopbarLayout::Compact,      widths.compact,       false, false, true},
        {TopbarLayout::Overflow,     widths.overflow,      false, false, true},
    };
    const auto check_width = [&](int available) {
        const auto layout = widths.layout_for(available);
        for (const auto& stage : stages) {
            if (available < stage.minimum)
                continue;
            require(layout == stage.layout, "Use the widest layout that fits");
            require(topbar_shows_feedback(layout) == stage.feedback, "Hide feedback first");
            require(topbar_shows_title(layout) == stage.title, "Hide the filename second");
            require(topbar_filament_menu(layout) == stage.menu, "Fold Filament Library third");
            return;
        }
        require(false, "No layout fits a supported width");
    };

    for (int available = widths.normal + 20; available >= widths.overflow; --available)
        check_width(available);
    for (int available = widths.overflow; available <= widths.normal + 20; ++available)
        check_width(available);
}

int main()
{
    check_prepare_pages();
    // Translated labels may grow without increasing the minimum icon row.
    const TopbarWidths english{1580, 1544, 1488, 1374, 1300, 1000};
    const TopbarWidths chinese{1480, 1444, 1388, 1318, 1195, 1000};
    for (const TopbarWidths& logical : {english, chinese}) {
        for (int scale_percent : {100, 125, 150, 200}) {
            auto scale = [scale_percent](int value) { return (value * scale_percent + 50) / 100; };
            check_topbar_layouts({scale(logical.normal), scale(logical.no_feedback), scale(logical.no_title),
                                  scale(logical.filament_menu), scale(logical.compact), scale(logical.overflow)});
        }
    }
    require(english.layout_for(1280) == TopbarLayout::Overflow, "Use icons for long labels on a small window");
    require(chinese.layout_for(1280) == TopbarLayout::Compact, "Keep text when shortened padding is enough");

    const TopbarWidths long_labels{1400, 1364, 1308, 1200, 1200, 1100};
    require(long_labels.layout_for(1199) == TopbarLayout::Overflow, "Long labels can have no compact savings");
    require(long_labels.layout_for(1200) == TopbarLayout::FilamentMenu, "Prefer the less compressed layout on a tie");
    require(long_labels.layout_for(1400) == TopbarLayout::Normal, "Restore all controls for long labels");
    std::cout << "Topbar layout checks passed\n";
}
