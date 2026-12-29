// The monolithic core archive references this GUI color utility. Same test-only
// implementation as tests/libslic3r/test_assembly_json_main.cpp; no GUI startup.
#include <algorithm>
#include <cmath>
void RGB2HSV(float r, float g, float b, float* h, float* s, float* v)
{
    const float maximum = std::max({r,g,b}), minimum = std::min({r,g,b});
    const float delta = maximum - minimum;
    if (std::abs(delta) < .001f) *h = 0;
    else if (maximum == r) *h = 60 * std::fmod((g-b)/delta,6.f);
    else if (maximum == g) *h = 60 * ((b-r)/delta+2);
    else *h = 60 * ((r-g)/delta+4);
    *s = std::abs(maximum) < .001f ? 0 : delta/maximum;
    *v = maximum;
}
