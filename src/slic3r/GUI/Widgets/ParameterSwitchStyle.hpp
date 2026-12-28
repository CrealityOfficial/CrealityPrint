#pragma once

#include <wx/brush.h>
#include <wx/graphics.h>
#include <wx/pen.h>
#include <cmath>

namespace Slic3r::GUI {

inline constexpr double parameter_switch_width = 30.0;
inline constexpr double parameter_switch_height = 16.0;

inline void draw_neutral_parameter_track(wxGraphicsContext& gc, bool dark, bool enabled)
{
    constexpr double width = parameter_switch_width;
    constexpr double height = parameter_switch_height;
    constexpr double border = 1.0;
    constexpr double inner_height = height - 2 * border;
    const int alpha = enabled ? 255 : 102;

    // Keep the 1 DIP border inside the track, including at fractional DPI.
    if (dark)
        gc.SetBrush(gc.CreateLinearGradientBrush(0, 0, 0, height, wxColour(21, 27, 34, alpha), wxColour(75, 85, 99, alpha)));
    else
        gc.SetBrush(wxBrush(wxColour(214, 217, 226, alpha * 3 / 4)));
    gc.DrawRoundedRectangle(0, 0, width, height, height / 2);

    // Blend the inset effects into the gradient so they fade with the disabled track.
    const wxColour top(dark ? "#1C2128" : "#E8E8ED");
    const wxColour bottom(dark ? "#232A32" : "#D3D4DB");
    const auto blend = [alpha](const wxColour& base, const wxColour& tint, double opacity) {
        const auto channel = [opacity](int from, int to) {
            return static_cast<unsigned char>(std::lround(from + (to - from) * opacity));
        };
        return wxColour(channel(base.Red(), tint.Red()), channel(base.Green(), tint.Green()),
                        channel(base.Blue(), tint.Blue()), alpha);
    };

    // Approximate the inset blur with a falloff centred 1 DIP below the inner edge.
    const wxColour shadow = dark ? *wxBLACK : *wxWHITE;
    const double opacity = dark ? 0.38 : 0.46;
    const double offset = 1.0 / inner_height;
    const double fade_end = (dark ? 3.0 : 2.0) / inner_height;
    wxGraphicsGradientStops fill(blend(top, shadow, opacity), blend(bottom, *wxWHITE, dark ? 0.05 : 0.0));
    fill.Add(blend(blend(top, bottom, offset), shadow, opacity / 2), offset);
    fill.Add(blend(top, bottom, fade_end), fade_end);
    if (dark) {
        // A hard transition keeps the bottom highlight one DIP wide.
        const auto edge = blend(top, bottom, 1.0 - offset);
        fill.Add(edge, 1.0 - offset);
        fill.Add(blend(edge, *wxWHITE, 0.05), 1.0 - offset);
    }

    // Replace the rim under the fill instead of stacking two translucent layers.
    const auto previous = gc.GetCompositionMode();
    if (!enabled)
        gc.SetCompositionMode(wxCOMPOSITION_SOURCE);
    gc.SetBrush(gc.CreateLinearGradientBrush(0, border, 0, height - border, fill));
    gc.DrawRoundedRectangle(border, border, width - 2 * border, inner_height, inner_height / 2);
    if (!enabled)
        gc.SetCompositionMode(previous);
}

inline void draw_parameter_switch(wxGraphicsContext& gc, bool dark, bool on, bool half_checked,
                                  bool enabled, bool hovered, bool pressed)
{
    constexpr double width = parameter_switch_width;
    constexpr double height = parameter_switch_height;
    constexpr double radius = height / 2;
    constexpr double diameter = 12.0;
    constexpr double inset = (height - diameter) / 2;

    // The pressed outline already has a half-stroke inset on all sides.
    gc.DisableOffset();
    gc.SetPen(*wxTRANSPARENT_PEN);
    if (on && enabled) {
        gc.SetBrush(wxBrush(wxColour("#1FCA63")));
        gc.DrawRoundedRectangle(0, 0, width, height, radius);
    } else {
        draw_neutral_parameter_track(gc, dark, enabled);
    }
    if (enabled && pressed) {
        gc.SetBrush(*wxTRANSPARENT_BRUSH);
        gc.SetPen(wxPen(wxColour(31, 202, 99, dark ? 36 : 61), 1));
        gc.DrawRoundedRectangle(0.5, 0.5, width - 1, height - 1, radius - 0.5);
        gc.SetPen(*wxTRANSPARENT_PEN);
    } else if (enabled && hovered) {
        gc.SetBrush(wxBrush(wxColour(255, 255, 255, dark ? 15 : 51)));
        gc.DrawRoundedRectangle(0, 0, width, height, radius);
    }

    const double x = half_checked ? (width - diameter) / 2 : on ? width - inset - diameter : inset;
    if (enabled) {
        // Fade the shadow over 1 DIP on either side of the edge, 1 DIP below the thumb.
        constexpr double r = diameter / 2;
        constexpr double blur = 1.0;
        const double cx = x + r, cy = inset + r + 1.0;
        const wxColour shadow(0, 0, 0, 61);
        wxGraphicsGradientStops stops(shadow, wxColour(0, 0, 0, 0));
        stops.Add(shadow, (r - blur) / (r + blur));
        gc.SetBrush(gc.CreateRadialGradientBrush(cx, cy, cx, cy, r + blur, stops));
        gc.DrawEllipse(cx - r - blur, cy - r - blur, diameter + 2 * blur, diameter + 2 * blur);

        const bool neutral_thumb = !dark && !on && !half_checked;
        const wxColour bottom(neutral_thumb ? "#F0F0F0" : "#D0EEE0");
        const wxColour rim = neutral_thumb ? wxColour(255, 255, 255, 204) : wxColour(240, 255, 243, 204);
        gc.SetBrush(gc.CreateLinearGradientBrush(0, inset, 0, inset + diameter, *wxWHITE, bottom));
        gc.SetPen(wxPen(rim, 1));
        gc.DrawEllipse(x + 0.5, inset + 0.5, diameter - 1, diameter - 1);
        gc.SetPen(*wxTRANSPARENT_PEN);
    } else {
        gc.SetBrush(wxBrush(wxColour(dark ? "#7C8794" : "#D6D9E2")));
        gc.DrawEllipse(x, inset, diameter, diameter);
    }
    if (half_checked) {
        gc.SetPen(wxPen(wxColour("#66717E"), 1));
        gc.StrokeLine(width / 2 - 2, radius, width / 2 + 2, radius);
    }
}

} // namespace Slic3r::GUI
