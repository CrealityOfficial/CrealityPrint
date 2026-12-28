#include "../../src/slic3r/GUI/Widgets/DialogRaster.hpp"
#include "../../src/imgui/checkbox_style.h"
#include "../../src/slic3r/GUI/Widgets/ParameterSwitchStyle.hpp"

#include <wx/init.h>
#include <memory>
#include <cstdlib>
#include <iostream>
#include <set>

using namespace Slic3r::GUI;

static void check(bool ok, const char* message, double scale)
{
    if (!ok) {
        std::cerr << message << " at " << scale * 100 << "%\n";
        std::exit(EXIT_FAILURE);
    }
}

static void check_action(DialogStyle::ActionFace& face, double scale, wxSize size_dip,
                         const wxColour& fill, const wxColour& border, bool primary = false)
{
    const wxSize size(wxRound(size_dip.x * scale), wxRound(size_dip.y * scale));
    const int stroke = wxRound(scale);
    const auto& bitmap = face.bitmap(size, scale, DialogStyle::action_radius_dip * scale, stroke, fill, border,
                                     primary ? DialogStyle::ActionRim::Primary : DialogStyle::ActionRim::Solid);
    // wxMSW client sizes already include display scaling.
    check(bitmap.IsOk() && bitmap.GetSize() == size, "Button bitmap scaled twice", scale);
    const wxImage image = bitmap.ConvertToImage();
    check(image.HasAlpha() && image.GetAlpha(0, 0) == 0, "Opaque square corner", scale);
    const int w = size.x, h = size.y;
    std::set<int> partial;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int alpha = image.GetAlpha(x, y);
            check(alpha == image.GetAlpha(w - 1 - x, y) && alpha == image.GetAlpha(x, h - 1 - y),
                  "Asymmetric button corners", scale);
            if (alpha != 0 && alpha != 255)
                partial.insert(alpha);
            if (alpha != 255)
                continue;

            const bool edge = x < stroke || y < stroke || x >= w - stroke || y >= h - stroke;
            wxColour expected = edge ? border : fill;
            if (primary && edge)
                expected = DialogStyle::primary_rim(double(x) / (w - 1));
            if ((primary || fill != border) && std::min(x, w - x - 1) < 6 * scale && std::min(y, h - y - 1) < 7 * scale)
                continue; // A fully opaque pixel can cover both the curved stroke and the fill.
            check(image.GetRed(x, y) == expected.Red() && image.GetGreen(x, y) == expected.Green() &&
                  image.GetBlue(x, y) == expected.Blue(), "Gradient or missing stroke", scale);
        }
    }
    check(partial.size() >= 3, "No antialiasing along the button curve", scale);
}

static void check_selection_feedback()
{
    const auto colour = [](CheckboxStyle::Color c) { return wxColour(c.r, c.g, c.b); };
    for (const bool dark : {false, true}) {
        const auto neutral = ControlFeedback::hover(dark);
        const auto accent = ControlFeedback::press(dark);
        check(colour(neutral.color) == (dark ? *wxWHITE : *wxBLACK) && neutral.alpha == (dark ? 15 : 10),
              "Wrong neutral hover tint", 1);
        check(colour(accent.color) == wxColour("#1FCA63") && accent.alpha == (dark ? 36 : 26),
              "Wrong pressed button tint", 1);
        check(ControlFeedback::field_border_alpha(dark, false, false) == 0 &&
              ControlFeedback::field_border_alpha(dark, true, true) == (dark ? 36 : 61) &&
              ControlFeedback::field_border_alpha(dark, false, true) == 217,
              "Wrong field border or press/focus priority", 1);
        check(colour(ControlFeedback::scope_text(dark, true)) == wxColour(dark ? "#BDC4CE" : "#697582") &&
              colour(ControlFeedback::scope_text(dark, true, true)) == wxColour(dark ? "#BDC4CE" : "#868A94"),
              "Wrong scope label highlight", 1);

        const auto empty = CheckboxStyle::face(dark, false, true, false, false);
        const auto over = CheckboxStyle::face(dark, false, true, true, false);
        const auto down = CheckboxStyle::face(dark, false, true, true, true, true);
        check(colour(over.fill) == wxColour(dark ? "#2C3239" : "#F5F5F5") && colour(over.border) == colour(empty.border),
              "Checkbox hover must change only the fill", 1);
        check(colour(down.border) == wxColour(dark ? "#5C8183" : "#75A89C") && colour(down.fill) == colour(empty.fill),
              "Checkbox press must change only the rim", 1);
        const auto normal = CheckboxStyle::face(dark, true, true, false, false);
        const auto hover = CheckboxStyle::face(dark, true, true, true, false);
        const auto press = CheckboxStyle::face(dark, true, true, true, true);
        check(colour(normal.fill) == wxColour("#1FCA63") && colour(normal.mark) == *wxWHITE, "Wrong checked colours", 1);
        for (auto state : {normal, hover, press})
            check(colour(state.border) == colour(state.fill), "Checked box has a rim", 1);
        check(colour(hover.fill) != colour(normal.fill) && colour(press.fill) != colour(hover.fill) &&
              colour(press.fill) != colour(normal.fill), "Missing pointer feedback", 1);
        for (bool checked : {false, true}) {
            for (bool hovered : {false, true}) {
                for (bool down : {false, true}) {
                    const auto box = CheckboxStyle::face(dark, checked, true, hovered, down);
                    const auto track = CheckboxStyle::track(dark, checked, true, hovered, down);
                    if (!checked) {
                        check(colour(box.fill) != colour(box.border), "Missing empty checkbox outline", 1);
                        const wxColour off(dark ? "#4B5563" : "#C5CCD6");
                        const auto idle_track = CheckboxStyle::track(dark, false, true, false, false);
                        check(colour(idle_track) == off, "Wrong off track fill", 1);
                        const auto expected = hovered || down
                            ? CheckboxStyle::blend(idle_track, CheckboxStyle::feedback(dark, false, down)) : idle_track;
                        check(colour(track) == colour(expected), "Wrong off switch feedback", 1);
                    } else {
                        check(colour(track) == colour(box.fill), "Inconsistent active colour", 1);
                    }
                    check(colour(CheckboxStyle::track(dark, checked, false, hovered, down)) ==
                          colour(CheckboxStyle::track(dark, checked, false, false, false)),
                          "Disabled switch reacted to input", 1);
                    const auto locked = CheckboxStyle::face(dark, checked, false, hovered, down, true);
                    const auto idle = CheckboxStyle::face(dark, checked, false, false, false);
                    check(colour(locked.fill) == colour(idle.fill) && colour(locked.border) == colour(idle.border),
                          "Disabled checkbox reacted to input", 1);
                }
            }
        }
    }
}

static void check_parameter_switch()
{
    static_assert(parameter_switch_width == 30 && parameter_switch_height == 16);
    static constexpr int width = 30 * 4, height = 16 * 4;
    constexpr int cx = width / 2, cy = height / 2;
    constexpr int diameter = 12 * 4, inset = 2 * 4;
    constexpr int on_center = width - inset - diameter / 2;
    for (bool dark : {false, true}) {
        const auto render = [dark](bool enabled, bool hovered, bool pressed, bool on = false, bool mixed = false) {
            wxImage image(width, height, true);
            image.InitAlpha();
            std::fill_n(image.GetAlpha(), width * height, 0);
            std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(image));
            check(gc != nullptr, "No switch renderer", 4);
            gc->Scale(4, 4);
            draw_parameter_switch(*gc, dark, on, mixed, enabled, hovered, pressed);
            gc.reset();
            return image;
        };
        const auto idle = render(true, false, false);
        const auto hover = render(true, true, false);
        const auto down = render(true, true, true);
        const auto disabled = render(false, true, true);
        const auto active = render(true, false, false, true);
        const auto mixed = render(true, false, false, false, true);
        check(active.GetAlpha(width - 2, cy) > 240 && active.GetAlpha(cx, height - 2) > 240,
              "Switch track must fill 30 x 16 DIP", 4);
        // At 4x the first and last four rows are the inside border. Sample clear of the thumb.
        const auto near_colour = [&](int y, const wxColour& expected) {
            return std::abs(idle.GetRed(cx, y) - expected.Red()) <= 3 &&
                   std::abs(idle.GetGreen(cx, y) - expected.Green()) <= 3 &&
                   std::abs(idle.GetBlue(cx, y) - expected.Blue()) <= 3;
        };
        if (dark) {
            check(near_colour(1, wxColour("#151B22")) && near_colour(height - 2, wxColour("#4B5563")),
                  "Wrong dark switch border gradient", 4);
            check(idle.GetGreen(cx, 5) < 29 && idle.GetGreen(cx, height - 6) > 48,
                  "Missing dark switch inset shadow or bottom highlight", 4);
        } else {
            for (int y : {1, height - 2})
                check(near_colour(y, wxColour("#D6D9E2")) && std::abs(idle.GetAlpha(cx, y) - 191) <= 1,
                      "Wrong translucent light switch border", 4);
            check(idle.GetRed(cx, 5) > 236 && near_colour(height - 6, wxColour("#D3D4DB")),
                  "Wrong light switch inset highlight or bottom fill", 4);
        }
        check(near_colour(cy, wxColour(dark ? "#20262D" : "#DEDEE4")) && idle.GetAlpha(cx, cy) == 255,
              "Wrong switch fill gradient", 4);
        check(hover.GetRed(cx, cy) > idle.GetRed(cx, cy), "Missing white hover overlay", 4);
        for (int y : {1, height - 2}) {
            check(down.GetRed(cx, y) < idle.GetRed(cx, y) || down.GetGreen(cx, y) > idle.GetGreen(cx, y),
                  "Missing green pressed rim", 4);
        }
        for (int y : {5, height - 6})
            check(down.GetRed(cx, y) == idle.GetRed(cx, y), "Off-centre pressed rim", 4);
        check(down.GetRed(cx, cy) == idle.GetRed(cx, cy), "Pressed switch changed fill", 4);
        for (int y : {1, 5, cy, height - 6, height - 2})
            check(std::abs(disabled.GetAlpha(cx, y) - 0.4 * idle.GetAlpha(cx, y)) <= 1,
                  "Disabled track opacity", 4);
        for (int x : {8, 24, 40})
            check(active.GetRed(x, cy) == 31 && active.GetGreen(x, cy) == 202 && active.GetBlue(x, cy) == 99,
                  "Active switch must be solid brand green", 4);
        // Measure the 12 DIP thumb through both axes, including its 2 DIP inset.
        for (int x = 0; x < width; ++x)
            check((active.GetRed(x, cy) > 130) == (x >= width - inset - diameter && x < width - inset),
                  "Wrong thumb width or horizontal inset", 4);
        for (int y = 0; y < height; ++y)
            check((active.GetRed(on_center, y) > 130) == (y >= inset && y < inset + diameter),
                  "Wrong thumb height or vertical inset", 4);
        const int off_center = inset + diameter / 2;
        const int top = inset + 8, bottom = height - 1 - top;
        const auto check_mint_thumb = [&](const wxImage& image, int x) {
            check(image.GetRed(x, top) > 245 && image.GetRed(x, bottom) < 225 &&
                  image.GetGreen(x, bottom) > 235 && image.GetBlue(x, bottom) > 220,
                  "Missing white to mint thumb gradient", 4);
        };
        check_mint_thumb(active, on_center);
        if (dark) {
            check_mint_thumb(idle, off_center);
        } else {
            for (const wxImage* image : {&idle, &hover, &down}) {
                for (int y : {inset + 1, top, cy, bottom, height - inset - 2}) {
                    const int red = image->GetRed(off_center, y);
                    check(std::abs(image->GetGreen(off_center, y) - red) <= 2 &&
                          std::abs(image->GetBlue(off_center, y) - red) <= 2,
                          "Light off thumb and rim must be neutral", 4);
                }
                check(image->GetRed(off_center, top) > image->GetRed(off_center, bottom) &&
                      image->GetRed(off_center, bottom) >= 238, "Missing light off thumb gradient", 4);
            }
        }
        check(active.GetRed(on_center, inset + 1) > 170 && active.GetRed(on_center, inset + 1) < 225 &&
              active.GetGreen(on_center, inset + 1) > 230, "Missing translucent thumb rim", 4);
        const int shadow_y = height - inset + 1;
        check(active.GetGreen(on_center, shadow_y) < active.GetGreen(on_center, shadow_y + 3) &&
              active.GetGreen(on_center, shadow_y + 3) < 202, "Missing soft shadow below thumb", 4);
        check(idle.GetRed(inset + diameter / 2, cy) > 225 && mixed.GetRed(cx, cy - diameter / 4) > 225 &&
              mixed.GetRed(cx, cy) < 180, "Off and mixed thumbs must be centred at 8 and 15 DIP", 4);
    }
}

int main()
{
    wxInitializer wx;
    if (!wx.IsOk())
        return EXIT_FAILURE;
    check_selection_feedback();
    check_parameter_switch();
    check(DialogStyle::action_size_dip() == wxSize(64, 24), "Unexpected dialog action size", 1.0);
    check(DialogStyle::preset_action_size_dip() == wxSize(100, 30), "Unexpected preset action size", 1.0);
    DialogStyle::ActionFace face;
    check(DialogStyle::primary_rim(0.0) == wxColour("#8DF5B6") &&
          DialogStyle::primary_rim(0.5) == wxColour("#1FCA63") &&
          DialogStyle::primary_rim(1.0) == wxColour("#56DCEE"), "Wrong primary rim stops", 1.0);
    using DialogStyle::ActionFeedback;
    using DialogStyle::ActionTone;
    struct StateCase {
        bool dark;
        ActionTone tone;
        const char *base, *rim, *hovered, *pressed;
    };
    const StateCase cases[] = {
        {true,  ActionTone::Accent,  "#1FCA63", "#1FCA63", "#3FD179", "#1BAD55"},
        {false, ActionTone::Accent,  "#1FCA63", "#1FCA63", "#4CD582", "#1DBE5D"},
        {true,  ActionTone::Neutral, "#20242A", "#4F5966", "#3F4348", "#1B1F24"},
        {false, ActionTone::Neutral, "#FAFAFD", "#C5D1DC", "#C8C8CA", "#EBEBEE"},
        {true,  ActionTone::Accent,  "#D63D44", "#D63D44", "#DC585E", "#B8343A"},
        {false, ActionTone::Accent,  "#D63D44", "#D63D44", "#DE6469", "#C93940"},
    };
    for (double scale : {1.0, 1.25, 1.5, 1.75, 2.0, 2.5}) {
        for (wxSize size : {DialogStyle::action_size_dip(), DialogStyle::preset_action_size_dip(),
                            wxSize(103, 24), wxSize(103, 30)}) {
            // A colour swatch can share the fill without the primary decoration.
            const wxColour green("#1FCA63");
            check_action(face, scale, size, green, green, true);
            check_action(face, scale, size, green, green);
            for (const auto& item : cases) {
                const wxColour base(item.base), rim(item.rim);
                const auto verify = [&](ActionFeedback state, const char* expected) {
                    const auto fill = DialogStyle::action_fill(base, state, item.dark, item.tone);
                    check(fill == wxColour(expected), "Wrong dialog feedback colour", scale);
                    check_action(face, scale, size, fill, rim, base == green);
                };
                verify(ActionFeedback::Normal, item.base);
                verify(ActionFeedback::Hovered, item.hovered);
                verify(ActionFeedback::Pressed, item.pressed);
                verify(ActionFeedback::Hovered, item.hovered);
                verify(ActionFeedback::Normal, item.base);
            }
        }
        const int radius = wxRound(14 * scale);
        int partial = 0;
        for (int x = 0; x <= radius; ++x) {
            double prev = 0;
            for (int y = 0; y <= radius; ++y) {
                const double outer = rounded_rect_coverage(x + 0.5, y + 0.5, radius);
                const double inner = rounded_rect_coverage(x + 0.5, y + 0.5, radius, wxRound(scale));
                check(0 <= inner && inner <= outer && outer <= 1 && outer >= prev,
                      "Invalid dialog rim coverage", scale);
                check(outer == rounded_rect_coverage(y + 0.5, x + 0.5, radius), "Asymmetric dialog curve", scale);
                partial += outer > 0 && outer < 1;
                prev = outer;
            }
        }
        check(partial >= radius, "Missing translucent dialog edge", scale);
    }
    return EXIT_SUCCESS;
}
