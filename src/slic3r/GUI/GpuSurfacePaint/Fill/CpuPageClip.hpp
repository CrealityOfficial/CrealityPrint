#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>

namespace Slic3r::GUI::PageFill::cpu_sparse {
inline bool clip_may_remove_geometry(const std::array<float,4>& plane,
    const std::array<double,3>& lo,const std::array<double,3>& hi)
{
    for(float value:plane)if(!std::isfinite(value))return true;
    for(std::size_t axis=0;axis<3u;++axis)
        if(!std::isfinite(lo[axis])||!std::isfinite(hi[axis])||lo[axis]>hi[axis])return true;
    if(plane==std::array<float,4>{})return false;
    double support=plane[3],magnitude=std::abs(support);
    for(std::size_t axis=0;axis<3u;++axis) {
        const double term=double(plane[axis])*(plane[axis]>=0.f?hi[axis]:lo[axis]);
        support+=term;
        magnitude+=std::abs(double(plane[axis]))*std::max(std::abs(lo[axis]),std::abs(hi[axis]));
    }
    if(!std::isfinite(support)||!std::isfinite(magnitude))return true;
    // A zero slider ratio retains a finite plane outside the bounding sphere.
    // Accept only a strict containing half-space, including float draw margin.
    const double margin=64.*std::numeric_limits<float>::epsilon()*magnitude;
    return !(support < -margin);
}
}
