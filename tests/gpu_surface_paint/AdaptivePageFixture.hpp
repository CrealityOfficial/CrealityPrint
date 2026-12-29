#pragma once
#include "libslic3r/SurfacePaint/SurfacePaintHierarchy.hpp"

inline Slic3r::SurfacePaintHierarchySnapshot adaptive_page_fixture()
{
    using namespace Slic3r;
    using K = SurfacePaintHierarchyNodeKind;
    using S = SurfacePaintState;
    using D = SurfacePaintSubdivision;
    const std::vector<SurfacePaintHierarchyNodeSnapshot> nodes{
        {{0,0,0}, K::Mixed, S::Invalid, D::Bisect2},
        {{0,1,0}, K::Mixed, S::Invalid, D::Trisect1},
        {{0,1,1}, K::Uniform, S(4)},
        {{0,2,0}, K::Uniform, S(5)},
        {{0,2,4}, K::Uniform, S(6)},
        {{0,2,8}, K::Uniform, S(7)}};
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    return snapshot;
}

// All three arities occur on the same level. Sorted low-first path digits
// interleave children of different parents and leave gaps in columns 2 and 3.
inline Slic3r::SurfacePaintHierarchySnapshot adaptive_sibling_fixture()
{
    using namespace Slic3r;
    using K = SurfacePaintHierarchyNodeKind;
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.nodes.push_back({{0,0,0},K::Mixed,SurfacePaintState::Invalid});
    const std::array<SurfacePaintSubdivision,4> splits{
        SurfacePaintSubdivision::Bisect1, SurfacePaintSubdivision::Red,
        SurfacePaintSubdivision::Trisect0, SurfacePaintSubdivision::Bisect2};
    for (unsigned p=0; p<4; ++p)
        snapshot.nodes.push_back({{0,1,p},K::Mixed,SurfacePaintState::Invalid,splits[p]});
    for (unsigned c=0; c<4; ++c)
        for (unsigned p=0; p<4; ++p)
            if (c < surface_paint_subdivision_child_count(splits[p]))
                snapshot.nodes.push_back({{0,2,p + 4u*c},K::Uniform,SurfacePaintState(1u+p+4u*c)});
    return snapshot;
}
