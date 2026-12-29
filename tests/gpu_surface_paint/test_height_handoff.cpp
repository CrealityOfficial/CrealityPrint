#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintDomainPreflight.hpp"
#include "nanosvg/nanosvg.h"
#include <iostream>
#include <stdexcept>

using namespace Slic3r;

static void require(bool value, const char* message)
{
    if (!value)
        throw std::runtime_error(message);
}

static void check_height_edit(bool red_refinement)
{
    indexed_triangle_set its;
    // Unequal edges expose the legacy one/two-edge subdivision at the band.
    its.vertices = {Vec3f(0, 0, 0), Vec3f(8, 0, 0), Vec3f(0, 0, 2)};
    its.indices = {Vec3i32(0, 1, 2)};
    TriangleMesh mesh(its);
    TriangleSelector selector(mesh);
    const auto blue = EnforcerBlockerType(2);
    const auto orange = EnforcerBlockerType(4);
    const auto identity = Transform3d::Identity();
    const TriangleSelector::ClippingPlane clip;
    selector.set_facet(0, blue);
    auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(
        0.8f, Vec3f(0, -10, 1), 0.2f, identity, clip);
    selector.select_patch(0, std::move(cursor), orange, identity, true, 0.f,
                          red_refinement);

    const auto annotation = selector.serialize();
    SurfacePaintLegacyVolumeInput input;
    input.volume_id = 1;
    input.facet_count = 1;
    input.legacy_data = &annotation;
    PaintDomainPreflightReport report;
    require(surface_paint_validate_exact_legacy_volume(input, report) ==
                PaintDomainPreflightFailure::None, "height edit must serialize validly");
    require(report.topology_normalized == !red_refinement,
            "height fixture must exercise the requested subdivision policy");
    SurfacePaintStore imported;
    require(surface_paint_preflight_legacy_volume({}, PaintDomainBudget::unlimited(), input, imported, report) ==
            PaintDomainPreflightResult::ShadowStoreAccepted && report.normalization_expansion_nodes == 0,
            "CPU height band did not import at native resolution");
    for (const auto& sample : {std::make_pair(SurfacePaintRationalBarycentric{{8, 3, 9}, 20}, orange),
                               std::make_pair(SurfacePaintRationalBarycentric{{13, 3, 4}, 20}, blue),
                               std::make_pair(SurfacePaintRationalBarycentric{{3, 3, 14}, 20}, blue)}) {
        SurfacePaintCellKey key;
        SurfacePaintState state;
        require(imported.query(1, 0, sample.first, key, state) && int(state) == int(sample.second),
                "height-band handoff changed the selected color");
    }
    TriangleSelector restored(mesh);
    restored.deserialize(annotation, false);
    require(restored.serialize() == annotation, "height edit must round-trip exactly");
    EnforcerBlockerType state;
    require(restored.query_source_facet_state_at_barycentric(0, Vec3f(.4f, .15f, .45f), state)
                && state == orange, "height band must receive its new color");
    require(restored.query_source_facet_state_at_barycentric(0, Vec3f(.65f, .15f, .2f), state)
                && state == blue, "existing color below the band must survive");
    require(restored.query_source_facet_state_at_barycentric(0, Vec3f(.15f, .15f, .7f), state)
                && state == blue, "existing color above the band must survive");
}

int main() try
{
    std::cout << "Checking legacy height topology" << std::endl;
    check_height_edit(false);
    std::cout << "Checking full-red reference height topology" << std::endl;
    check_height_edit(true);
    std::cout << "PASS height handoff topology, exact serialization and preserved outside colors\n";
}

catch (const std::exception& error)
{
    std::cerr << "FAIL: " << error.what() << std::endl;
    return 1;
}
