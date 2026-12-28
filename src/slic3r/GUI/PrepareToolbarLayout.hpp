#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

namespace Slic3r::GUI {

struct PreparePrinterLayout {
    static constexpr float image_side  = 28.0f;
    static constexpr float field_width = 183.0f; // Includes the edit button.
    static constexpr float action_side = 20.0f;

    static constexpr float width(float padding, float gap)
    {
        // Cover, selector, Wi-Fi, settings and disclosure.
        return 2 * padding + image_side + field_width + 3 * action_side + 4 * gap;
    }
};

inline float prepare_separator_line_width(float scale)
{
    return std::max(1.0f, std::round(scale));
}

// The layout already inserts a normal tool gap on either side of a
// separator. Reserve only the extra space needed to reach 8 DIP per side.
inline float prepare_separator_width(float scale, float tool_gap)
{
    const float extra = std::max(0.0f, std::round(8.0f * scale) - tool_gap);
    return prepare_separator_line_width(scale) + 2.0f * extra;
}

struct PrepareToolbarPage {
    int index = 0;
    int count = 1;
    float offset = 0.0f;
    float width = 0.0f;
};

// Page turns advance past complete tools only. The viewport may also show
// part of the following tool, which is still included on the next page.
inline PrepareToolbarPage prepare_toolbar_page(const std::vector<float>& tool_starts, float icon_width,
                                                float available, float arrow_lane, int requested)
{
    PrepareToolbarPage page;
    if (tool_starts.empty() || available <= 0.0f)
        return page;

    const float content_right = tool_starts.back() + icon_width;
    requested = std::max(0, requested);
    int index = 0;
    for (size_t first = 0; first < tool_starts.size(); ++index) {
        const float start = tool_starts[first];
        const float room = available - (first == 0 ? 0.0f : arrow_lane);
        size_t end = tool_starts.size();
        // The final page can use the space otherwise reserved for Next.
        if (content_right - start > room) {
            end = first + 1;
            while (end < tool_starts.size() && tool_starts[end] + icon_width - start <= room - arrow_lane)
                ++end;
        }
        if (index <= requested) {
            const bool last = end == tool_starts.size();
            page.index = index;
            page.width = std::min(content_right, last ? room : room - arrow_lane);
            // Align the last tool to the right and fill any spare space on its left.
            page.offset = last ? std::min(start, content_right - page.width) : start;
        }
        first = end;
    }
    page.count = index;
    return page;
}

} // namespace Slic3r::GUI
