#pragma once
#include "CpuPagePredicate.hpp"
#include "SmartFillParameters.hpp"

namespace Slic3r::GUI::PageFill::cpu_sparse {
// TriangleSelector::seed_fill_select_triangles semantics: propagate on original
// faces, ignoring paint labels; selecting a root includes all its painted leaves.
// Two bits per source face replace any expansion of the subdivision hierarchy.
template<class GetSeed>
Selection select_smart_fill(Source& source, const TriangleMesh& mesh,
    const SmartFillParameters& parameters, const Predicate& predicate,
    size_t seed_count, GetSeed&& get_seed, bool members_only = false)
{
    source.check();
    detail::require(parameters.neighbors && parameters.neighbors->size() == source.facets() &&
        mesh.its.indices.size() == source.facets(), "Page smart fill source neighbors unavailable");
    detail::require(parameters.normal_matrix.allFinite() && std::isfinite(parameters.overhang_angle) &&
        parameters.overhang_angle >= 0.f && parameters.overhang_angle <= 90.f,
        "Page smart fill invalid overhang parameters");
    GeometryPredicate normals(mesh, -1.f, {}, false);
    const float overhang_limit = -std::cos(Geometry::deg2rad(parameters.overhang_angle));
    SurfacePaintHostVector<uint8_t> flags((uint64_t(source.facets()) + 3u) / 4u, 0u);
    auto state = [&](uint32_t root) { return (flags[root / 4u] >> (2u * (root % 4u))) & 3u; };
    auto mark = [&](uint32_t root, uint8_t value) { flags[root / 4u] |= uint8_t(value << (2u * (root % 4u))); };
    Selection result;
    const auto admit = [&](uint32_t root) {
        if (state(root)) return;
        mark(root, 1u);
        // Match the legacy float inverse-transpose/normalization and strict Z comparison.
        if (parameters.overhang_angle != 0.f &&
            !((parameters.normal_matrix * normals.normal(root)).normalized().z() < overhang_limit)) return;
        mark(root, 2u);
        result.members.push_back({root, 0u, 0u, 0u});
    };
    size_t next = 0u;
    for (size_t seed = 0u; seed < seed_count; ++seed) {
        source.check();
        const auto root = get_seed(seed);
        detail::require(root < source.facets(), "Page smart fill seed out of range");
        // Legacy SMART_FILL does not clip the initial hit; only neighbors are clipped.
        admit(root);
        while (next < result.members.size()) {
            if ((next & 255u) == 0u) source.check();
            const auto current = result.members[next++][0];
            for (int neighbor : (*parameters.neighbors)[current]) {
                if (neighbor < 0) continue;
                detail::require(uint32_t(neighbor) < source.facets(), "Page smart fill neighbor out of range");
                if (!state(uint32_t(neighbor)) && predicate.admissible({uint32_t(neighbor),0u,0u,0u}) &&
                    predicate.cross(current, uint32_t(neighbor))) admit(uint32_t(neighbor));
            }
        }
    }
    uint64_t comparisons = 0u;
    std::sort(result.members.begin(), result.members.end(), [&](const Key& a, const Key& b) {
        if ((comparisons++ & 4095u) == 0u) source.check();
        return a[0] < b[0];
    });
    if (!members_only) for (size_t index = 0u; index < result.members.size(); ++index) {
        if ((index & 255u) == 0u) source.check();
        const auto root = result.members[index][0];
        for (uint32_t edge = 0u; edge < 3u; ++edge) {
            const int neighbor = (*parameters.neighbors)[root][edge];
            if (neighbor >= 0 && (state(uint32_t(neighbor)) & 2u)) continue;
            const auto& a = detail::Root[edge];
            const auto& b = detail::Root[(edge + 1u) % 3u];
            result.boundaries.push_back({root,0u,0u,0u,edge,0u,uint32_t(detail::D),UINT32_MAX});
            result.contours.push_back(detail::draw_edge(root,a,b));
        }
    }
    source.check(); return result;
}
}
