#include "slic3r/GUI/GpuSurfacePaint/Geometry/SparsePipeline.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <iostream>
#include <stdexcept>
#include <string>

using namespace Slic3r;
using namespace Slic3r::GUI;

namespace {
void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

indexed_triangle_set make_grid(size_t facet_count)
{
    constexpr uint32_t width = 4096u;
    const size_t cells = (facet_count + 1u) / 2u;
    const size_t rows = (cells + width - 1u) / width;
    indexed_triangle_set mesh;
    mesh.vertices.reserve((rows + 1u) * (width + 1u));
    for (size_t y = 0; y <= rows; ++y)
        for (uint32_t x = 0; x <= width; ++x)
            mesh.vertices.emplace_back(float(x), float(y), 0.f);
    mesh.indices.reserve(facet_count);
    for (size_t cell = 0; cell < cells; ++cell) {
        const int a = int((cell / width) * (width + 1u) + cell % width);
        const int b = a + 1;
        const int c = a + int(width) + 1;
        mesh.indices.emplace_back(a, b, c);
        if (mesh.indices.size() < facet_count)
            mesh.indices.emplace_back(b, c + 1, c);
    }
    return mesh;
}

void verify_reachability(const indexed_triangle_set& mesh,
                         const SurfacePaintFacetTopology& topology)
{
    PaintBrushFootprint brush;
    brush.primitive = PaintBrushPrimitive::Sphere;
    brush.start_world = {{0.5f, 0.5f, 0.f}};
    brush.end_world = brush.start_world;
    brush.radius_world = 0.1f;
    std::vector<uint32_t> reached;
    PaintFacetReachabilityReport report;
    const auto status = paint_reference_facet_region_grow(
        mesh, topology, 0u, brush, SurfacePaintTransformMetric{},
        PaintFacetReachabilityGates{}, reached, report);
    require(surface_paint_facet_reachability_result_publishes_region(status),
            "hierarchy reachability rejected valid CPU topology");
    require(reached == std::vector<uint32_t>({0u, 1u}),
            "brush must cross the shared edge and reach both facets");
}

void verify_topology(const indexed_triangle_set& mesh)
{
    std::shared_ptr<SurfacePaintFacetTopology> topology;
    PaintTopologyBuildReport report;
    const auto result = gpu_paint_prepare_facet_region_topology(mesh, topology, report);
    require(result == PaintTopologyBuildResult::Success, "CPU topology build failed");
    require(topology && topology->facet_count() == mesh.indices.size(),
            "authority topology must include every source facet");
    verify_reachability(mesh, *topology);
    std::cout << "PASS facets=" << mesh.indices.size()
              << " cpu_topology_ready=1 reachable_facets=2\n";
}
} // namespace

int main(int argc, char** argv)
{
    try {
        constexpr size_t large_count = 19071213u;
        const auto mesh = make_grid(2u);
        verify_topology(mesh);
        auto invalid = mesh;
        invalid.indices[0][0] = -1;
        auto topology = std::make_shared<SurfacePaintFacetTopology>();
        PaintTopologyBuildReport report;
        require(gpu_paint_prepare_facet_region_topology(invalid, topology, report) ==
                    PaintTopologyBuildResult::InvalidVertexIndex,
                "invalid geometry must still be rejected");
        require(!topology && report.invalid_facet == 0u,
                "failed mesh revision must not retain stale topology");
        std::cout << "PASS invalid vertex rejected; stale topology cleared\n";
        if (argc > 1 && std::string(argv[1]) == "--large")
            verify_topology(make_grid(large_count));
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
