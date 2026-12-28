#pragma once
#include "BorrowedFacetNeighbors.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string>

namespace Slic3r::GUI::PageHoverTest {
inline void check_borrowed_facet_neighbors() {
    const auto check=[](bool value,const char* why) {
        if(!value)throw std::runtime_error(why);
    };
    const auto mesh_for=[](std::initializer_list<stl_triangle_vertex_indices> faces) {
        indexed_triangle_set mesh;
        mesh.vertices={{0.f,0.f,0.f},{1.f,0.f,0.f},{0.f,1.f,0.f},
            {0.f,-1.f,0.f},{0.f,0.f,1.f}};
        mesh.indices=faces;
        return mesh;
    };
    const auto build=[&](const indexed_triangle_set& mesh) {
        SurfacePaintFacetTopology topology;
        PaintTopologyBuildReport report;
        check(surface_paint_build_facet_topology(mesh,topology,report)==PaintTopologyBuildResult::Success,
            "borrowed neighbor self-test topology build failed");
        return topology;
    };
    for(const auto& mesh:{mesh_for({{0,1,2}}),mesh_for({{0,1,2},{1,0,3}})}) {
        const auto topology=build(mesh);
        const BorrowedFacetNeighbors borrowed(topology);
        const auto expected=its_face_neighbors(mesh);
        check(borrowed.size()==expected.size(),"borrowed neighbor source count mismatch");
        for(size_t root=0;root<expected.size();++root)
            check(borrowed[root]==expected[root],"borrowed neighbor differs from production directed adjacency");
    }
    const auto rejected=[&](std::initializer_list<stl_triangle_vertex_indices> faces,const char* reason) {
        const auto topology=build(mesh_for(faces));
        bool matched=false;
        try {(void)BorrowedFacetNeighbors(topology)[0];}
        catch(const std::runtime_error& error) {matched=std::string(error.what()).find(reason)!=std::string::npos;}
        check(matched,reason);
    };
    rejected({{0,1,2},{0,1,3}},"inconsistent winding");
    rejected({{0,1,2},{1,0,3},{0,1,4}},"non-manifold");
    rejected({{0,1,2},{0,1,2}},"duplicate face");
    rejected({{0,1,2},{0,2,1}},"opposite face");
    rejected({{0,1,1}},"degenerate");

    const auto topology=build(mesh_for({{0,1,2}}));
    const BorrowedFacetNeighbors borrowed(topology);
    for(const size_t root:{borrowed.size(),std::numeric_limits<size_t>::max()}) {
        bool rejected_range=false;
        try {(void)borrowed[root];}
        catch(const std::runtime_error& error) {
            rejected_range=std::string(error.what()).find("root out of range")!=std::string::npos;
        }
        check(rejected_range,"borrowed neighbor bounds check failed");
    }
    const SurfacePaintFacetTopology empty;
    check(BorrowedFacetNeighbors(empty).size()==0u,"borrowed empty topology size mismatch");
}
}
