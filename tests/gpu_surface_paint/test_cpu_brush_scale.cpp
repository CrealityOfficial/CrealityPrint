#include "libslic3r/TriangleSelector.hpp"

#include <array>
#include <cmath>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace Slic3r;

namespace {

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

struct Selector : TriangleSelector {
    using TriangleSelector::TriangleSelector;
    float edge_limit() const { return std::sqrt(m_edge_limit_sqr); }
};

TriangleMesh square_mesh(const Vec3f& scale)
{
    return TriangleMesh(
        std::vector<Vec3f>{Vec3f::Zero(), Vec3f(1.f / scale.x(), 0.f, 0.f),
                          Vec3f(1.f / scale.x(), 1.f / scale.y(), 0.f), Vec3f(0.f, 1.f / scale.y(), 0.f)},
        std::vector<Vec3i32>{Vec3i32(0, 1, 2), Vec3i32(0, 2, 3)});
}

void paint(Selector& selector, const Vec3f& scale, float radius, TriangleSelector::CursorType type,
           bool dragging, EnforcerBlockerType state, bool split = true)
{
    Transform3d transform = Transform3d::Identity();
    transform.scale(scale.cast<double>());
    const Vec3f start_world = dragging ? Vec3f(0.23f, 0.57f, 0.f) : Vec3f(0.27f, 0.17f, 0.f);
    const Vec3f start = start_world.cwiseQuotient(scale);
    const Vec3f end = Vec3f(0.76f, 0.64f, 0.f).cwiseQuotient(scale);
    const Vec3f camera = Vec3f(0.5f, 0.5f, 5.f).cwiseQuotient(scale);
    auto cursor = dragging ?
        TriangleSelector::DoublePointCursor::cursor_factory(start, end, camera, radius, type, transform, {}) :
        TriangleSelector::SinglePointCursor::cursor_factory(start, camera, radius, type, transform, {});
    selector.select_patch(dragging ? 1 : 0, std::move(cursor), state, transform, split);
}

void check_world_precision()
{
    for (const float scale : {1.f, 0.00393701f, 0.125f, 4.f, 254.f}) {
        const Vec3f scaling = Vec3f::Constant(scale);
        const auto mesh = square_mesh(scaling);
        for (const auto type : {TriangleSelector::CIRCLE, TriangleSelector::SPHERE}) {
            for (const bool dragging : {false, true}) {
                Selector selector(mesh);
                for (const float radius : {0.4f, 0.1f}) {
                    paint(selector, scaling, radius, type, dragging, EnforcerBlockerType::ENFORCER, false);
                    const float expected_mm = radius == 0.4f ? 0.05f : 0.02f;
                    const float actual_mm = selector.edge_limit() * scale;
                    std::cout << "precision scale=" << scale << " radius=" << radius
                              << " actual_mm=" << actual_mm << " expected_mm=" << expected_mm << '\n';
                    require(std::abs(actual_mm - expected_mm) < 1e-6f,
                            "CPU brush precision changes with uniform model scaling");
                }
            }
        }
    }
}

void check_precision_refresh()
{
    const auto mesh = square_mesh(Vec3f::Ones());
    Selector selector(mesh);
    paint(selector, Vec3f::Ones(), 0.4f, TriangleSelector::SPHERE, false, EnforcerBlockerType::ENFORCER, false);
    // The local brush radius stays at 0.4 while the world scale changes.
    paint(selector, Vec3f::Constant(2.f), 0.8f, TriangleSelector::SPHERE, false, EnforcerBlockerType::ENFORCER, false);
    require(std::abs(selector.edge_limit() * 2.f - 0.05f) < 1e-6f,
            "unchanged local radius reused a stale precision after scaling");
    paint(selector, Vec3f(2.f, 3.f, 4.f), 0.4f, TriangleSelector::SPHERE, false, EnforcerBlockerType::ENFORCER, false);
    require(std::abs(selector.edge_limit() - 0.05f) < 1e-6f,
            "non-uniform scaling must measure the precision in world coordinates");

    Transform3d transform = Transform3d::Identity();
    transform.scale(0.125);
    selector.select_patch(0, std::make_unique<TriangleSelector::HeightRange>(
        0.f, Vec3f(0.f, 0.f, 10.f), 0.4f, transform, TriangleSelector::ClippingPlane{}),
        EnforcerBlockerType::ENFORCER, transform, false);
    require(std::abs(selector.edge_limit() - 0.1f) < 1e-6f,
            "height-range precision must remain in world coordinates");
    paint(selector, Vec3f::Constant(0.125f), 0.4f, TriangleSelector::SPHERE, false, EnforcerBlockerType::ENFORCER, false);
    require(std::abs(selector.edge_limit() * 0.125f - 0.05f) < 1e-6f,
            "switching back from height range reused its precision");
}

TriangleSelector::TriangleSplittingData paint_square(const Vec3f& scale, TriangleSelector::CursorType type)
{
    const auto mesh = square_mesh(scale);
    Selector selector(mesh);
    paint(selector, scale, 0.18f, type, false, EnforcerBlockerType::ENFORCER);
    paint(selector, scale, 0.35f, type, true, EnforcerBlockerType::BLOCKER);
    require(selector.has_facets(EnforcerBlockerType::ENFORCER) && selector.has_facets(EnforcerBlockerType::BLOCKER),
            "fixture did not retain both painted states");
    auto data = selector.serialize();
    require(data.bitstream.size() > 8u, "fixture did not exercise subdivision");
    Selector restored(mesh);
    restored.deserialize(data);
    require(restored.serialize().bitstream == data.bitstream, "paint serialization changed the subdivision");
    return data;
}

void check_painted_subdivision()
{
    for (const auto type : {TriangleSelector::CIRCLE, TriangleSelector::SPHERE}) {
        const auto reference = paint_square(Vec3f::Ones(), type);
        const std::array<Vec3f, 5> scales{Vec3f::Constant(0.00393701f), Vec3f::Constant(0.125f),
                                        Vec3f::Constant(4.f), Vec3f::Constant(254.f), Vec3f(0.5f, 2.f, 4.f)};
        for (const Vec3f& scale : scales) {
            const auto actual = paint_square(scale, type);
            require(actual.triangles_to_split == reference.triangles_to_split &&
                    actual.bitstream == reference.bitstream && actual.used_states == reference.used_states,
                    "same world geometry and brush produced different painted subdivisions");
        }
        std::cout << "matching painted subdivisions: cursor=" << int(type)
                  << " encoded_nodes=" << reference.bitstream.size() / 4u << '\n';
    }
}

} // namespace

int main()
{
    try {
        check_world_precision();
        check_precision_refresh();
        check_painted_subdivision();
        std::cout << "CPU brush scale regression passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
