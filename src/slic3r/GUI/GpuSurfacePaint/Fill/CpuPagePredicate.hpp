#pragma once
#include "CpuSparseCore.hpp"
#include "BlockPredicates.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTypes.hpp"
#include <array>
#include <cmath>

namespace Slic3r::GUI::PageFill::cpu_sparse {
// The caller owns an immutable mesh for the entire query. No model-sized
// normal/vertex table is allocated; a bounded direct-mapped normal cache helps
// repeated contacts without changing the production float predicate.
class GeometryPredicate final : public Predicate {
public:
    bool filters_members() const override { return m_angle_active||m_clip_active; }
    uint32_t max_canonical_depth() const override {return kSurfacePaintMaxLevel;}
    GeometryPredicate(const TriangleMesh& mesh,float angle,std::array<float,4> plane,bool clip_active,
                      PredicateCosts* costs=nullptr)
        :m_mesh(mesh),m_plane(plane),m_clip_active(clip_active),m_angle_active(angle>=-EPSILON),
         m_threshold(threshold(angle)),m_costs(costs)
    {
        for(const float value:plane)detail::require(std::isfinite(value),"predicate invalid clipping plane");
    }
    bool admissible(Source& source,const Key& key) const override {
        return admissible(key,m_clip_active?detail::trail(source,key):SplitTrail{});
    }
    bool admissible(const Key& key) const override {return admissible(key,{});}
    bool admissible(const Key& key,const SplitTrail& trail) const {
        detail::ScopedQueryCost<PredicateCosts> timing(m_costs,&PredicateCosts::admissible_calls,&PredicateCosts::admissible_ns);
        detail::require(key[0]<m_mesh.its.indices.size()&&key[3]<=31u&&
            (detail::path(key)>>(2u*key[3]))==0u,"predicate invalid logical key");
        if(!m_clip_active)return true;
        const auto triangle=leaf_vertices(key,trail);
        const Vec3f normal(m_plane[0],m_plane[1],m_plane[2]);
        const float offset=-m_plane[3];
        for(const auto& point:triangle) {
            detail::require(point.allFinite(),"predicate nonfinite leaf vertex");
            if(normal.dot(point)-offset>0.f)return false;
        }
        return true;
    }
    std::array<Vec3f,3> leaf_vertices(const Key& key,const SplitTrail& trail={}) const {
        detail::ScopedQueryCost<PredicateCosts> timing(m_costs,&PredicateCosts::leaf_vertices_calls,&PredicateCosts::leaf_vertices_ns);
        detail::require(key[0]<m_mesh.its.indices.size()&&key[3]<=31u&&
            (detail::path(key)>>(2u*key[3]))==0u,"predicate invalid logical key");
        const auto& face=m_mesh.its.indices[key[0]];
        std::array<Vec3f,3> triangle{vertex(face[0]),vertex(face[1]),vertex(face[2])};
        for(uint32_t depth=0u;depth<key[3];++depth) {
            // Match TriangleSelector::triangle_midpoint_or_allocate: float
            // midpoint construction, rather than double root interpolation.
            triangle=detail::split_triangle(triangle,trail.at(depth),(detail::path(key)>>(2u*depth))&3u,
                [](const Vec3f& a,const Vec3f& b)->Vec3f{return .5f*(a+b);});
        }
        return triangle;
    }
    bool cross(uint32_t from,uint32_t to) const override {
        detail::ScopedQueryCost<PredicateCosts> timing(m_costs,&PredicateCosts::cross_calls,&PredicateCosts::cross_ns);
        detail::require(from<m_mesh.its.indices.size()&&to<m_mesh.its.indices.size(),"predicate normal root range");
        if(!m_angle_active)return true;
        const Vec3f first=normal(from),second=normal(to);
        return !(block_source_edge_weight(first,second)<m_threshold);
    }
private:
    static double threshold(float angle) {
        detail::require(std::isfinite(angle),"predicate invalid angle");
        return (angle<0.f?-1.:std::cos(double(Geometry::deg2rad(angle))))-EPSILON;
    }
    Vec3f vertex(int index) const {
        detail::require(index>=0&&size_t(index)<m_mesh.its.vertices.size(),"predicate vertex range");
        const auto& point=m_mesh.its.vertices[size_t(index)];
        detail::require(point.allFinite(),"predicate nonfinite source vertex");return point;
    }
public:
    // Shared by graph construction so all leaves of a face reuse its exact
    // production normal, including the zero vector for a collinear face.
    const Vec3f& normal(uint32_t root) const {
        detail::require(root<m_mesh.its.indices.size(),"predicate normal root range");
        auto& entry=m_normals[root%m_normals.size()];
        if(entry.root!=root) {
            if(m_costs)++m_costs->normal_cache_misses;
            const auto& face=m_mesh.its.indices[root];
            for(int index:face)(void)vertex(index);
            entry.value=block_source_normal(m_mesh.its,root);entry.root=root;
        } else if(m_costs)++m_costs->normal_cache_hits;
        return entry.value;
    }
private:
    struct Normal {uint32_t root=UINT32_MAX;Vec3f value=Vec3f::Zero();};
    const TriangleMesh& m_mesh;
    const std::array<float,4> m_plane;
    const bool m_clip_active,m_angle_active;
    const double m_threshold;
    PredicateCosts* m_costs;
    mutable std::array<Normal,64u> m_normals;
};
} // namespace Slic3r::GUI::PageFill::cpu_sparse
