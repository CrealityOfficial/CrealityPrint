#include <catch2/catch.hpp>
#include <test_utils.hpp>

#include <libslic3r/TriangleMesh.hpp>
#include <libslic3r/MeshBoolean.hpp>

using namespace Slic3r;

TEST_CASE("CGAL and TriangleMesh conversions", "[MeshBoolean]") {
    TriangleMesh sphere = make_sphere(1.);
    
    auto cgalmesh_ptr = MeshBoolean::cgal::triangle_mesh_to_cgal(sphere);
    
    REQUIRE(cgalmesh_ptr);
    REQUIRE(! MeshBoolean::cgal::does_self_intersect(*cgalmesh_ptr));
    
    TriangleMesh M = MeshBoolean::cgal::cgal_to_triangle_mesh(*cgalmesh_ptr);
    
    REQUIRE(M.its.vertices.size() == sphere.its.vertices.size());
    REQUIRE(M.its.indices.size() == sphere.its.indices.size());
    
    REQUIRE(M.volume() == Approx(sphere.volume()));
    
    REQUIRE(! MeshBoolean::cgal::does_self_intersect(M));
}

TEST_CASE("Subtract complete solid volumes", "[MeshBoolean]") {
    TriangleMesh source = make_cube(10., 10., 10.);
    TriangleMesh cutter = make_cube(4., 4., 4.);

    SECTION("A fully contained source disappears") {
        cutter.translate(2.f, 2.f, 2.f);
        REQUIRE(MeshBoolean::mcut::subtract_volume(cutter, source));
        CHECK(cutter.empty());
    }
    SECTION("An enclosed cutter creates a cavity that survives a subsequent cut") {
        cutter.translate(2.f, 2.f, 2.f);
        REQUIRE(MeshBoolean::mcut::subtract_volume(source, cutter));
        CHECK(source.volume() == Approx(936.));
        TriangleMesh inside_cavity = make_cube(1., 1., 1.);
        inside_cavity.translate(3.f, 3.f, 3.f);
        REQUIRE(MeshBoolean::mcut::subtract_volume(source, inside_cavity));
        CHECK(source.volume() == Approx(936.));
    }
    SECTION("Only the overlapping material is removed") {
        cutter.translate(8.f, 2.f, 2.f);
        REQUIRE(MeshBoolean::mcut::subtract_volume(source, cutter));
        CHECK(source.volume() == Approx(968.));
    }
    SECTION("A disjoint cutter preserves the source mesh exactly") {
        const auto original = source.its;
        cutter.translate(15.f, 0.f, 0.f);
        REQUIRE(MeshBoolean::mcut::subtract_volume(source, cutter));
        CHECK(source.its.vertices == original.vertices);
        CHECK(source.its.indices == original.indices);
    }
    SECTION("An unreferenced vertex does not change solid containment") {
        auto geometry = cutter.its;
        geometry.vertices.emplace_back(1.f, 1.f, 1.f);
        cutter = TriangleMesh(std::move(geometry));
        cutter.translate(2.f, 2.f, 2.f);
        REQUIRE(MeshBoolean::mcut::subtract_volume(source, cutter));
        CHECK(source.volume() == Approx(936.));
    }
    SECTION("Canceling during fragment extraction leaves the source intact") {
        cutter.translate(8.f, 2.f, 2.f);
        bool canceled = false;
        REQUIRE_FALSE(MeshBoolean::mcut::subtract_volume(source, cutter, [&] { return canceled; },
            [&](float progress) { canceled = progress >= 30.f; }));
        REQUIRE(canceled);
        CHECK(source.volume() == Approx(1000.));
    }
    SECTION("Canceling leaves the source mesh intact") {
        REQUIRE_FALSE(MeshBoolean::mcut::subtract_volume(source, cutter, [] { return true; }));
        CHECK(source.volume() == Approx(1000.));
    }
}
