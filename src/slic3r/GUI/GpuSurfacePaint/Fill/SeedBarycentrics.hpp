#ifndef GPU_PAINT_PAGE_FILL_SEED_BARYCENTRICS_HPP
#define GPU_PAINT_PAGE_FILL_SEED_BARYCENTRICS_HPP
#include <array>
#include <cmath>
namespace Slic3r::GUI::PageFill {
// Binary32 source vertices and ray hit, as owned by the real painter.
inline bool seed_barycentrics(const std::array<float,3>& a,
    const std::array<float,3>& b,const std::array<float,3>& c,
    const std::array<float,3>& hit,std::array<float,2>& result)
{
    std::array<double,3> u{},v{},w{},normal{};
    for(unsigned i=0;i<3;++i){
        if(!std::isfinite(a[i])||!std::isfinite(b[i])||!std::isfinite(c[i])||!std::isfinite(hit[i]))return false;
        u[i]=double(b[i])-a[i];v[i]=double(c[i])-a[i];w[i]=double(hit[i])-a[i];
    }
    for(unsigned i=0;i<3;++i){const auto j=(i+1u)%3u,k=(i+2u)%3u;normal[i]=u[j]*v[k]-u[k]*v[j];}
    unsigned axis=0;
    for(unsigned i=1;i<3;++i)if(std::abs(normal[i])>std::abs(normal[axis]))axis=i;
    const auto i=(axis+1u)%3u,j=(axis+2u)%3u;
    const double den=normal[axis];
    if(den==0.||!std::isfinite(den))return false;
    // Dominant-axis projection avoids the squared-condition-number cancellation
    // of the Gram determinant, including very thin but representable triangles.
    result={float((w[i]*v[j]-w[j]*v[i])/den),float((u[i]*w[j]-u[j]*w[i])/den)};
    return std::isfinite(result[0])&&std::isfinite(result[1]);
}
}
#endif
