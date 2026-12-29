#pragma once

// Keep the native and canvas controls on the same palette. Alpha is in bytes
// so both renderers also round translucent states the same way.
namespace ControlFeedback {
struct Color { int r, g, b; };
struct Feedback { Color color; int alpha; };

constexpr Color green{31, 202, 99};
constexpr Color white{255, 255, 255};
constexpr Color black{0, 0, 0};

constexpr Color blend(Color base, Feedback overlay)
{
    const auto channel = [a = overlay.alpha](int from, int to) { return (from * (255 - a) + to * a + 127) / 255; };
    return {channel(base.r, overlay.color.r), channel(base.g, overlay.color.g), channel(base.b, overlay.color.b)};
}

constexpr Feedback hover(bool dark)
{
    return dark ? Feedback{white, 15} : Feedback{black, 10};
}

constexpr Feedback press(bool dark)
{
    return {green, dark ? 36 : 26};
}

constexpr int field_border_alpha(bool dark, bool pressed, bool focused)
{
    return pressed ? (dark ? 36 : 61) : focused ? 217 : 0;
}

constexpr Color scope_text(bool dark, bool hovered, bool inset = false)
{
    const Color ink = dark ? Color{178, 186, 198} : inset ? Color{104, 109, 121} : Color{67, 83, 99};
    return hovered ? blend(ink, {white, dark ? 36 : 51}) : ink;
}
} // namespace ControlFeedback
