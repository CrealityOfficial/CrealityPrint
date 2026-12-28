#pragma once

#include <wx/bitmap.h>
#include <wx/colour.h>
#include <wx/gdicmn.h>
#include <wx/image.h>
#include <algorithm>
#include <cmath>

namespace Slic3r::GUI {

// Distances are measured from the pixel centre to the nearest outer edges.
// Both the window region and the button face use the same coverage on each
// side. Only pixels intersecting the arc need the subpixel samples.
inline double rounded_rect_coverage(double x, double y, double radius, double inset = 0.0)
{
    const double edge = std::min(x, y) - inset;
    if (edge <= -0.5)
        return 0.0;
    const double dx = radius - x, dy = radius - y;
    if (dx <= 0.0 || dy <= 0.0 || radius <= inset)
        return std::clamp(edge + 0.5, 0.0, 1.0);

    const double r = radius - inset;
    const double distance2 = dx * dx + dy * dy;
    constexpr double half_diagonal = 0.7071067811865476;
    if (r >= half_diagonal && distance2 <= (r - half_diagonal) * (r - half_diagonal))
        return 1.0;
    if (distance2 >= (r + half_diagonal) * (r + half_diagonal))
        return 0.0;
    constexpr int samples = 8;
    int covered = 0;
    for (int j = 0; j < samples; ++j) {
        const double sy = std::max(0.0, dy + (j + 0.5) / samples - 0.5);
        for (int i = 0; i < samples; ++i) {
            const double sx = std::max(0.0, dx + (i + 0.5) / samples - 0.5);
            covered += sx * sx + sy * sy <= r * r;
        }
    }
    return double(covered) / (samples * samples);
}

namespace DialogStyle {

enum class ActionFeedback { Normal, Hovered, Pressed };
enum class ActionTone { Neutral, Accent };

// Composite the original dialog overlay into the flat interior. The rim and
// glyphs stay outside the overlay and the rasterizer clips the corners once.
inline wxColour action_fill(const wxColour& base, ActionFeedback feedback, bool dark,
                            ActionTone tone = ActionTone::Accent)
{
    if (feedback == ActionFeedback::Normal)
        return base;
    const bool pressed = feedback == ActionFeedback::Pressed;
    const int alpha = dark ? 36 : (pressed ? 15 : 51);
    // On the near-white secondary face use 20% black (51/255) for hover.
    // Coloured actions and the dark theme retain their white highlight.
    const int tint = pressed || (!dark && tone == ActionTone::Neutral) ? 0 : 255;
    const auto blend = [alpha, tint](int channel) {
        return (channel * (255 - alpha) + tint * alpha + 127) / 255;
    };
    return wxColour(blend(base.Red()), blend(base.Green()), blend(base.Blue()));
}

// Compact dialogs and the preset editor share the face, but have different footer layouts.
inline wxSize action_size_dip() { return wxSize(64, 24); }
inline wxSize preset_action_size_dip() { return wxSize(100, 30); }
inline constexpr double action_radius_dip = 4.0;

// Only primary dialog actions use the three-stop inner stroke. Keep the
// decoration independent of the fill so pointer feedback stays flat.
enum class ActionRim { Solid, Primary };

inline wxColour primary_rim(double position)
{
    const double t = std::clamp(position, 0.0, 1.0) * 2.0;
    const auto channel = [t](int top, int middle, int bottom) {
        return static_cast<unsigned char>(std::lround(t < 1.0 ? top + (middle - top) * t
                                                             : middle + (bottom - middle) * (t - 1.0)));
    };
    return wxColour(channel(0x8D, 0x1F, 0x56), channel(0xF5, 0xCA, 0xDC), channel(0xB6, 0x63, 0xEE));
}

// Drawing the fill and the stroked outline separately can leave a light seam
// and half-pixel offsets at fractional DPI. Rasterize them together, then
// reuse the alpha bitmap until the size, scale or visual state changes.
class ActionFace
{
public:
    const wxBitmap& bitmap(wxSize size, double content_scale, double radius, int stroke,
                           const wxColour& fill, const wxColour& border, ActionRim rim = ActionRim::Solid)
    {
#ifdef __WXMSW__
        // GetClientSize and FromDIP already give device pixels on MSW.
        // Scaling the bitmap again clips its bottom and right edges.
        wxUnusedVar(content_scale);
        constexpr double scale = 1.0;
#else
        const double scale = content_scale;
#endif
        if (!m_bitmap.IsOk() || size != m_size || scale != m_scale || radius != m_radius ||
            stroke != m_stroke || fill != m_fill || border != m_border || rim != m_rim) {
            m_size = size;
            m_scale = scale;
            m_radius = radius;
            m_stroke = stroke;
            m_fill = fill;
            m_border = border;
            m_rim = rim;
            const int w = wxRound(size.x * scale), h = wxRound(size.y * scale);
            radius = std::min(radius * scale, std::min(w, h) * 0.5);
            wxImage image(w, h, false);
            image.InitAlpha();
            auto* rgb = image.GetData();
            auto* alpha = image.GetAlpha();
            const bool primary = rim == ActionRim::Primary;
            const double inset = stroke * scale;
            for (int y = 0; y < h; ++y) {
                const double dy = std::min(y, h - 1 - y) + 0.5;
                for (int x = 0; x < w; ++x) {
                    const double dx = std::min(x, w - 1 - x) + 0.5;
                    const double outer = rounded_rect_coverage(dx, dy, radius);
                    const double inner = !primary && fill == border ? outer : rounded_rect_coverage(dx, dy, radius, inset);
                    // CSS linear-gradient(90deg) runs left to right. Sample
                    // only the pixels touched by the one-DIP inside stroke.
                    const wxColour edge = primary && inner < outer
                        ? primary_rim(double(x) / std::max(1, w - 1)) : border;
                    const double fraction = outer > 0.0 ? inner / outer : 0.0;
                    const auto mix = [fraction](int edge, int centre) {
                        return static_cast<unsigned char>(std::lround(edge + (centre - edge) * fraction));
                    };
                    *rgb++ = mix(edge.Red(), fill.Red());
                    *rgb++ = mix(edge.Green(), fill.Green());
                    *rgb++ = mix(edge.Blue(), fill.Blue());
                    *alpha++ = static_cast<unsigned char>(std::lround(255.0 * outer));
                }
            }
            m_bitmap = wxBitmap(image, -1, scale);
        }
        return m_bitmap;
    }

private:
    wxBitmap m_bitmap;
    wxSize m_size;
    double m_scale = 0.0, m_radius = 0.0;
    int m_stroke = 0;
    ActionRim m_rim = ActionRim::Solid;
    wxColour m_fill, m_border;
};

} // namespace DialogStyle
} // namespace Slic3r::GUI
