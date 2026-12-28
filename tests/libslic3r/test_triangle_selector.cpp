#include <catch2/catch.hpp>

#include <cmath>
#include <cstddef>
#include <utility>

#include "libslic3r/TriangleSelector.hpp"

using namespace Slic3r;

namespace {

class InspectableTriangleSelector : public TriangleSelector
{
public:
    using TriangleSelector::TriangleSelector;

    float edge_limit() const { return std::sqrt(m_edge_limit_sqr); }
    int root_split_sides() const { return m_triangles.front().number_of_split_sides(); }
    std::size_t triangle_storage_size() const { return m_triangles.size(); }
};

float world_edge_limit_for_scale(float mesh_to_world_scale)
{
    const float inverse_scale = 1.f / mesh_to_world_scale;
    TriangleMesh mesh = make_cube(inverse_scale, inverse_scale, inverse_scale);
    InspectableTriangleSelector selector(mesh);

    Transform3d trafo = Transform3d::Identity();
    trafo.scale(mesh_to_world_scale);

    const Vec3f center = Vec3f::Zero();
    const Vec3f camera_pos(0.f, 0.f, 10.f * inverse_scale);
    auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(
        center, camera_pos, 0.4f, TriangleSelector::CursorType::SPHERE, trafo, TriangleSelector::ClippingPlane());

    selector.select_patch(0, std::move(cursor), EnforcerBlockerType::ENFORCER, trafo, false);
    return selector.edge_limit() * mesh_to_world_scale;
}

} // namespace

TEST_CASE("Triangle selector edge limit is invariant under uniform scaling", "[TriangleSelector]")
{
    constexpr float imported_3mf_scale = 0.00393701f;

    const float identity_edge_limit = world_edge_limit_for_scale(1.f);
    const float scaled_edge_limit   = world_edge_limit_for_scale(imported_3mf_scale);

    REQUIRE(identity_edge_limit == Approx(0.05f));
    REQUIRE(scaled_edge_limit == Approx(identity_edge_limit));
}

TEST_CASE("Triangle selector bisects only the longest edge under non-uniform scaling", "[TriangleSelector]")
{
    TriangleMesh mesh(
        std::vector<Vec3f>{Vec3f(0.f, 0.f, 0.f), Vec3f(0.f, 0.f, 1.f), Vec3f(0.02f, 0.f, 0.f)},
        std::vector<Vec3i32>{Vec3i32(0, 1, 2)});
    InspectableTriangleSelector selector(mesh);
    Transform3d trafo = Transform3d::Identity();
    trafo.scale(Vec3d(1., 1., 4.));
    auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(
        Vec3f(0.f, 0.f, 0.5f), Vec3f(0.f, 10.f, 0.5f), 0.1f,
        TriangleSelector::CursorType::SPHERE, trafo, TriangleSelector::ClippingPlane());

    selector.select_patch(0, std::move(cursor), EnforcerBlockerType::ENFORCER, trafo, true);

    REQUIRE(selector.root_split_sides() == 1);
    REQUIRE(selector.triangle_storage_size() > 1);

    const TriangleSelector::TriangleSplittingData serialized = selector.serialize();
    InspectableTriangleSelector restored(mesh);
    restored.deserialize(serialized);
    const TriangleSelector::TriangleSplittingData roundtrip = restored.serialize();

    REQUIRE(roundtrip.triangles_to_split == serialized.triangles_to_split);
    REQUIRE(roundtrip.bitstream == serialized.bitstream);
    REQUIRE(roundtrip.used_states == serialized.used_states);
}

TEST_CASE("Triangle selector keeps large-brush subdivision bounded", "[TriangleSelector]")
{
    TriangleMesh mesh(
        std::vector<Vec3f>{Vec3f(0.f, 0.f, 0.f), Vec3f(0.f, 0.f, 30.f), Vec3f(0.02f, 0.f, 0.f)},
        std::vector<Vec3i32>{Vec3i32(0, 1, 2)});
    InspectableTriangleSelector selector(mesh);
    Transform3d trafo = Transform3d::Identity();
    trafo.scale(Vec3d(1., 1., 3.8516));
    auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(
        Vec3f(0.f, 0.f, 15.f), Vec3f(0.f, 10.f, 15.f), 6.05f,
        TriangleSelector::CursorType::SPHERE, trafo, TriangleSelector::ClippingPlane());

    selector.select_patch(0, std::move(cursor), EnforcerBlockerType::ENFORCER, trafo, true);

    // One-edge bisection should grow with the long edge, rather than with the
    // branching factor of a three-edge recursive split.
    REQUIRE(selector.triangle_storage_size() < 20000);
}
