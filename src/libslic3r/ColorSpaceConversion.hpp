#ifndef slic3r_ColorSpaceConversion_hpp_
#define slic3r_ColorSpaceConversion_hpp_

#include <algorithm>
#include <cmath>

namespace Slic3r {

// RGB components, saturation and value are in [0, 1]. Preserve the legacy
// hue (which may be negative) and the near-gray/black thresholds used by
// flush-volume calculations and GUI color conversion.
inline void rgb_to_hsv(float r, float g, float b, float* h, float* s, float* v)
{
    float Cmax = std::max(std::max(r, g), b);
    float Cmin = std::min(std::min(r, g), b);
    float delta = Cmax - Cmin;

    if (std::abs(delta) < 0.001) {
        *h = 0.f;
    }
    else if (Cmax == r) {
        *h = 60.f * std::fmod((g - b) / delta, 6.f);
    }
    else if (Cmax == g) {
        *h = 60.f * ((b - r) / delta + 2);
    }
    else {
        *h = 60.f * ((r - g) / delta + 4);
    }

    if (std::abs(Cmax) < 0.001) {
        *s = 0.f;
    }
    else {
        *s = delta / Cmax;
    }

    *v = Cmax;
}

} // namespace Slic3r

#endif
