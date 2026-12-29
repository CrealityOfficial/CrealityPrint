#pragma once

#include "control_feedback.h"

struct ImDrawList;
struct ImVec2;

// Shared by native check boxes, data view cells and the OpenGL controls.
// Keep the palette independent of wx and ImGui so both paths round identically.
namespace CheckboxStyle {
using ControlFeedback::Color;
using ControlFeedback::Feedback;
using ControlFeedback::green;
using ControlFeedback::white;
using ControlFeedback::black;
using ControlFeedback::blend;
struct Face { Color fill, border, mark; };

constexpr float size = 16.f;
constexpr float radius = 3.2f;
constexpr float stroke = 1.8f;

// Selected controls use the scope switch feedback. Empty controls and
// clickable list rows use the quieter toolbar feedback.
constexpr Feedback feedback(bool dark, bool selected, bool pressed)
{
    if (selected)
        return pressed ? Feedback{black, dark ? 36 : 15} : Feedback{white, dark ? 36 : 51};
    return pressed ? ControlFeedback::press(dark) : ControlFeedback::hover(dark);
}

constexpr Face face(bool dark, bool checked, bool enabled, bool hovered, bool pressed, bool focused = false)
{
    if (!enabled) {
        const Color muted = dark ? Color{73, 82, 94} : Color{192, 200, 211};
        const Color empty = dark ? Color{44, 50, 59} : Color{234, 237, 242};
        return {checked ? muted : empty, muted, dark ? Color{177, 186, 197} : white};
    }
    if (checked) {
        const Color fill = hovered || pressed ? blend(green, feedback(dark, true, pressed)) : green;
        return {fill, fill, white};
    }
    const Color normal = dark ? Color{31, 37, 45} : white;
    const Color fill = hovered && !pressed ? blend(normal, ControlFeedback::hover(dark)) : normal;
    const Color outline = dark ? Color{102, 117, 136} : Color{144, 157, 174};
    const int alpha = ControlFeedback::field_border_alpha(dark, pressed, focused && !hovered);
    return {fill, blend(outline, {green, alpha}), white};
}

// A switch has a single solid track. Give the off state enough contrast
// against the settings panel and the preview without a checkbox outline.
constexpr Color track(bool dark, bool on, bool enabled, bool hovered, bool pressed)
{
    if (!enabled || on)
        return face(dark, on, enabled, hovered, pressed).fill;
    const Color off = dark ? Color{75, 85, 99} : Color{197, 204, 214};
    return hovered || pressed ? blend(off, feedback(dark, false, pressed)) : off;
}

// Pure drawing. The owning widget or list row handles input exactly once.
void draw(ImDrawList& list, const ImVec2& pos, float side, bool dark, bool checked, bool mixed,
          bool enabled, bool hovered, bool pressed);
}
