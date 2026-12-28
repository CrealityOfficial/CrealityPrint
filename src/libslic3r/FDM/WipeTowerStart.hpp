#ifndef slic3r_WipeTowerStart_hpp_
#define slic3r_WipeTowerStart_hpp_

#include <algorithm>

namespace Slic3r::WipeTowerStart {

// All distances are in mm along the first straight, independent of its direction.
// A pre-flush layout works in doubles and allows the exact midpoint.
template<class T>
constexpr T offset(T length, T requested, T clearance = T(0))
{
    return std::min(std::max(T(0), requested), std::max(T(0), T(0.5) * length - clearance));
}

template<class T>
struct Stroke {
    T forward;
    T behind; // Distance past the start on the return stroke.
};

template<class T>
constexpr Stroke<T> ironing(T available, T inset, T min_tail = T(0))
{
    T forward = std::min(T(3), std::max(T(0), available));
    if (available > forward && available - forward < min_tail)
        forward = std::max(T(0), available - min_tail);
    const T back = T(0.5) * forward;
    return {forward, inset > 0 ? std::min(back, inset) : back};
}

} // namespace Slic3r::WipeTowerStart

#endif
