#include "libslic3r/TriangleSelector.hpp"
#include "page_hover/hierarchy/CpuPageRegionSessionReplay.hpp"
#include "page_hover/host/PageSelectionRegression.hpp"
#include "page_hover/host/ContourCompactionRegression.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageFillBatch.hpp"
#include "nanosvg/nanosvg.h"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <limits>
#include <thread>

using namespace Slic3r;
namespace fill = Slic3r::GUI::PageFill;
namespace sparse = fill::cpu_sparse;
namespace replay = Slic3r::GUI::PageHoverTest::cpu_sparse::region_session_replay;
namespace graph_replay = Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay;

namespace {
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }

struct Legacy : TriangleSelector {
    using TriangleSelector::TriangleSelector;
    void labels(const std::vector<uint32_t>& values) {
        require(values.size() == m_triangles.size(), "legacy fixture must contain unsplit roots");
        for (size_t i = 0; i < values.size(); ++i) m_triangles[i].set_state(EnforcerBlockerType(values[i]));
    }
    void paint_split(uint32_t root) {
        const auto& face = m_mesh.its.indices[root];
        const Vec3f hit = (m_mesh.its.vertices[face[0]] + m_mesh.its.vertices[face[1]] + m_mesh.its.vertices[face[2]]) / 3.f;
        select_patch(int(root), SinglePointCursor::cursor_factory(hit, hit + Vec3f(0.f,0.f,10.f),
            .25f, SPHERE, Transform3d::Identity(), ClippingPlane{}), EnforcerBlockerType(1), Transform3d::Identity(), true);
        require(m_triangles[root].is_split(), "legacy SMART_FILL fixture brush did not split its source face");
        for (size_t i = 0; i < m_triangles.size(); ++i)
            if (m_triangles[i].valid() && !m_triangles[i].is_split())
                m_triangles[i].set_state(EnforcerBlockerType(i % 3u));
    }
    std::vector<uint32_t> smart(const TriangleMesh& mesh, uint32_t root, float angle,
        std::array<float,4> plane, bool clipped, const Transform3d& transform, float overhang) {
        const auto& face = mesh.its.indices.at(root);
        const Vec3f hit = (mesh.its.vertices[face[0]] + mesh.its.vertices[face[1]] + mesh.its.vertices[face[2]]) / 3.f;
        const auto clip = clipped ? ClippingPlane({plane[0],plane[1],plane[2],-plane[3]}) : ClippingPlane{};
        seed_fill_select_triangles(hit, int(root), transform, clip, angle, overhang, true);
        std::vector<uint32_t> result;
        for (const auto& triangle : m_triangles)
            if (triangle.valid() && !triangle.is_split() && triangle.is_selected_by_seed_fill())
                result.push_back(uint32_t(triangle.source_triangle));
        std::sort(result.begin(), result.end());
        result.erase(std::unique(result.begin(), result.end()), result.end());
        return result;
    }
    std::vector<uint32_t> select(const TriangleMesh& mesh, uint32_t root, float angle,
                                 std::array<float,4> plane, bool clipped) {
        const auto& face = mesh.its.indices.at(root);
        const Vec3f hit = (mesh.its.vertices[face[0]] + mesh.its.vertices[face[1]] + mesh.its.vertices[face[2]]) / 3.f;
        // Page predicates use ax+by+cz+d; legacy ClippingPlane stores the opposite offset.
        const auto clip = clipped ? ClippingPlane({plane[0],plane[1],plane[2],-plane[3]}) : ClippingPlane{};
        bucket_fill_select_triangles(hit, int(root), clip, angle, true, true);
        std::vector<uint32_t> result;
        for (size_t i = 0; i < m_triangles.size(); ++i) {
            const auto& triangle = m_triangles[i];
            require(triangle.valid() && !triangle.is_split(), "legacy changed source topology");
            if (triangle.is_selected_by_seed_fill()) result.push_back(uint32_t(i));
        }
        return result;
    }
};

std::shared_ptr<replay::Input> input_from(TriangleMesh mesh)
{
    auto input = std::make_shared<replay::Input>();
    input->mesh = std::move(mesh);
    const auto& its = input->mesh.its;
    input->labels.assign(its.indices.size(), 0u);
    input->links.assign(its.indices.size(), {});
    const auto neighbors = its_face_neighbors(its);
    for (uint32_t root = 0; root < its.indices.size(); ++root) {
        const auto& face = its.indices[root];
        for (uint32_t edge = 0; edge < 3u; ++edge) {
            const int other = neighbors[root][edge];
            if (other < 0) continue;
            const auto& target = its.indices[size_t(other)];
            bool found = false;
            for (uint32_t back = 0; back < 3u; ++back) {
                if (face[edge] == target[(back+1u)%3u] && face[(edge+1u)%3u] == target[back]) {
                    require(!found && neighbors[size_t(other)][back] == int(root), "fixture requires reciprocal directed edges");
                    input->links[root][edge] = {uint32_t(other), uint8_t(back), true}; found = true;
                }
            }
            require(found, "fixture missing matching neighbor edge");
        }
    }
    return input;
}

std::shared_ptr<replay::Input> chain()
{
    TriangleMesh mesh;
    mesh.its.vertices = {{0,0,0},{1,0,0},{2,0,0},{0,1,0},{2,1,0}};
    mesh.its.indices = {{0,1,3},{1,0,2},{1,2,4}};
    return input_from(std::move(mesh));
}

std::vector<uint32_t> click(const std::shared_ptr<replay::Input>& input, uint32_t root,
                            float angle, std::array<float,4> plane, bool clipped)
{
    SurfacePaintHostMemoryScope scope(128ull << 20);
    graph_replay::Fixture source(input);
    sparse::GeometryPredicate predicate(input->mesh, angle, plane, clipped);
    sparse::FillBatchStats stats;
    auto region = sparse::build_fill_batch(source, 1u,
        [root](size_t) { return sparse::FillBatchSeed{root,{.2f,.3f,.5f}}; },
        3u, SurfacePaintRevision{}, &predicate, stats, [] {});
    std::vector<uint32_t> result;
    for (size_t i = 0; i < region->cell_count(); ++i) {
        const auto cell = region->cell_at(i);
        require(cell.key.level == 0u && cell.key.child_path == 0u && cell.target == 3u,
                "click changed a uniform source root or target");
        result.push_back(cell.key.facet_id);
    }
    std::sort(result.begin(), result.end());
    region.reset();
    require(scope.valid && scope.peak_bytes <= scope.limit_bytes, "click escaped Host ownership/cap");
    return result;
}

std::vector<uint32_t> hover(const std::shared_ptr<sparse::RegionSession>& session, uint32_t root,
                            float angle, std::array<float,4> plane, bool clipped)
{
    auto query = replay::request(angle, root); query.plane = plane; query.clipped = clipped;
    const auto id = session->submit(query);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    std::optional<sparse::RegionSession::Lease> lease;
    while (!(lease = session->poll(id))) {
        if (std::chrono::steady_clock::now() >= deadline) {
            session->cancel(id);
            throw std::runtime_error("finite compatibility hover deadline");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto& result = lease->result();
    require(result.complete, result.error.data());
    std::vector<uint32_t> selected;
    for (const auto& key : result.selected.members) {
        require(key[1] == 0u && key[2] == 0u && key[3] == 0u, "hover changed uniform source root");
        selected.push_back(key[0]);
    }
    std::sort(selected.begin(), selected.end());
    return selected;
}

std::vector<uint32_t> compare(Legacy& legacy, const std::shared_ptr<replay::Input>& input,
    const std::shared_ptr<sparse::RegionSession>& session, uint32_t root, float angle,
    std::array<float,4> plane = {}, bool clipped = false)
{
    const auto labels_before = input->labels;
    const auto expected = legacy.select(input->mesh, root, angle, plane, clipped);
    require(click(input, root, angle, plane, clipped) == expected, "Page click differs from actual legacy CPU selection");
    require(hover(session, root, angle, plane, clipped) == expected, "Page hover differs from actual legacy CPU selection");
    require(input->labels == labels_before, "read-only selection changed existing painting");
    std::cout << "Legacy/Page collinear comparison facets=" << input->mesh.its.indices.size()
              << " seed=" << root << " angle=" << angle << " clipped=" << clipped
              << " selected=" << expected.size() << '\n';
    return expected;
}

void small_chain()
{
    auto input = chain(); Legacy legacy(input->mesh); legacy.labels(input->labels);
    auto session = sparse::RegionSession::create(input->session_input(input));
    // These expected sets also prevent a shared mistake in both implementations.
    for (float angle : {0.f,33.f,89.99f})
        require(compare(legacy,input,session,0u,angle) == std::vector<uint32_t>{0u}, "small-angle boundary crossed zero normal");
    for (float angle : {89.9999f,90.f,-1.f})
        require(compare(legacy,input,session,0u,angle) == std::vector<uint32_t>({0u,1u,2u}), "legacy EPSILON/disabled-angle passage lost");
    require(compare(legacy,input,session,0u,90.f,{0,1,0,0},true) == std::vector<uint32_t>({0u,1u}), "clipping boundary lost");
    require(session->metrics().cache_builds == 1u && session->metrics().cache_ready, "finite zero normal prevented hover graph reuse");
    replay::closed(session);
    require(fill::block_source_normal(input->mesh.its,1u) == Vec3f::Zero(), "zero normal was replaced");
    require(fill::block_source_edge_weight(Vec3f::Zero(),Vec3f::UnitZ()) == 0.f &&
            fill::block_source_edge_weight(Vec3f::Zero(),Vec3f::Zero()) == 0.f, "zero dot weight changed");

    auto colored_input = chain(); colored_input->labels[2] = 2u;
    Legacy colored(colored_input->mesh); colored.labels(colored_input->labels);
    auto colored_session = sparse::RegionSession::create(colored_input->session_input(colored_input));
    for (float angle : {90.f,-1.f})
        require(compare(colored,colored_input,colored_session,0u,angle) == std::vector<uint32_t>({0u,1u}), "same-color boundary lost");
    replay::closed(colored_session);
}

void invalid_guards()
{
    auto input = chain();
    for (float value : {std::numeric_limits<float>::quiet_NaN(),std::numeric_limits<float>::infinity()}) {
        bool rejected = false;
        try { (void)fill::block_source_edge_weight(Vec3f(value,0,0),Vec3f::Zero()); }
        catch (const std::runtime_error&) { rejected = true; }
        require(rejected, "nonfinite neighbor normal became acceptable beside zero");
    }
    input->mesh.its.indices[1][0] = int(input->mesh.its.vertices.size());
    bool rejected = false;
    try { sparse::GeometryPredicate predicate(input->mesh,90.f,{},false); (void)predicate.cross(0u,1u); }
    catch (const std::runtime_error&) { rejected = true; }
    require(rejected, "invalid source vertex index accepted");
}

void smart_fill_compatibility()
{
    for (auto input : {input_from(make_cube(2.,2.,2.)), chain()}) {
        Legacy legacy(input->mesh); legacy.paint_split(0u);
        // Mixed Page paint must not constrain geometric SMART_FILL or make a
        // target-colored seed a no-op when neighboring roots still differ.
        input->labels.assign(input->mesh.its.indices.size(), 2u);
        input->groups.push_back({1u,0u,2u,1u}); input->labels[0]=0x80000000u;
        auto session=sparse::RegionSession::create(input->session_input(input));
        fill::SmartFillParameters parameters;parameters.neighbors=legacy.source_neighbors_owner();
        Transform3d transform=Transform3d::Identity();
        transform.rotate(Eigen::AngleAxisd(0.6,Vec3d::UnitX()));transform.scale(Vec3d(1.,2.,0.5));
        parameters.normal_matrix=transform.linear().inverse().transpose().cast<float>();
        for (float overhang : {0.f,45.f}) for (float angle : {0.f,30.f,90.f})
        for (bool clipped : {false,true}) for (uint32_t root=0;root<input->labels.size();++root) {
            parameters.overhang_angle=overhang;
            const std::array<float,4> plane{1.f,0.f,0.f,-1.f};
            const auto expected=legacy.smart(input->mesh,root,angle,plane,clipped,transform,overhang);
            auto query=replay::request(angle,root);query.mode=fill::SelectionMode::SmartFill;
            query.smart_fill=parameters;query.plane=plane;query.clipped=clipped;
            {
                auto lease=replay::await(session,session->submit(query));const auto& result=lease.result();
                require(result.complete,result.error.data());std::vector<uint32_t> actual;
                for (const auto& key:result.selected.members) {
                    require(key[1]==0u&&key[2]==0u&&key[3]==0u,"SMART_FILL expanded painted leaves");actual.push_back(key[0]);
                }
                require(actual==expected,"SMART_FILL hover differs from actual split legacy selector");
                require(session->metrics().cache_builds==0u,"SMART_FILL built a color-component graph");
            }
            SurfacePaintHostMemoryScope scope(128ull<<20);graph_replay::Fixture source(input);
            sparse::GeometryPredicate predicate(input->mesh,angle,plane,clipped);sparse::FillBatchStats stats;
            auto result=sparse::build_fill_batch(source,2u,[&](size_t){return sparse::FillBatchSeed{root,{.2f,.3f,.5f}};},
                1u,SurfacePaintRevision{},&predicate,stats,[]{},fill::SelectionMode::SmartFill,&input->mesh,&parameters);
            std::vector<uint32_t> actual;
            for (size_t i=0;i<result->cell_count();++i) {
                const auto cell=result->cell_at(i);require(cell.key.level==0u&&cell.target==1u,"SMART_FILL click changed root intent");
                actual.push_back(cell.key.facet_id);
            }
            std::sort(actual.begin(),actual.end());
            require(actual==expected,"SMART_FILL click differs from actual split legacy selector");
            require(source.child_reads==0u,"SMART_FILL click expanded existing paint");
            result.reset();require(scope.valid&&scope.peak_bytes<=scope.limit_bytes,"SMART_FILL escaped Host cap");
        }
        replay::closed(session);
        SurfacePaintHostMemoryScope scope(128ull<<20);graph_replay::Fixture source(input);
        sparse::GeometryPredicate predicate(input->mesh,30.f,{},false);
        source.cancel_at=1u;
        graph_replay::rejects([&]{sparse::select_smart_fill(source,input->mesh,parameters,predicate,1u,[](size_t){return 0u;});},"cancelled");
        source.cancel_at=UINT64_MAX;source.pressure_at=source.checks+1u;
        graph_replay::rejects([&]{sparse::select_smart_fill(source,input->mesh,parameters,predicate,1u,[](size_t){return 0u;});},"low memory");
    }
    std::cout<<"SMART_FILL: split legacy CPU, Page hover and bounded click compatibility passed\n";
}

void benchy(const char* path)
{
    TriangleMesh mesh; require(mesh.ReadSTLFile(path), "bundled Benchy import failed");
    require(mesh.its.indices.size() == 225154u, "unexpected repaired Benchy source facet count");
    auto input = input_from(std::move(mesh));
    uint32_t bad = UINT32_MAX, seed = UINT32_MAX; size_t zero_faces = 0;
    for (uint32_t root = 0; root < input->mesh.its.indices.size(); ++root) {
        const auto normal = its_face_normal(input->mesh.its, int(root));
        require(normal.allFinite(), "bundled Benchy has unexpected nonfinite normals");
        if (normal.squaredNorm() != 0.f) continue;
        ++zero_faces;
        for (const auto& link : input->links[root]) if (seed == UINT32_MAX && link.root != UINT32_MAX &&
            its_face_normal(input->mesh.its, int(link.root)).squaredNorm() > 0.f) {bad=root;seed=link.root;}
    }
    require(zero_faces == 11u && seed != UINT32_MAX, "import did not retain the expected distinct-vertex collinear faces");
    std::cout << "Imported Benchy zero_faces=" << zero_faces << " bad_source_facet=" << bad << " adjacent_seed=" << seed << '\n';
    Legacy legacy(input->mesh); auto session = sparse::RegionSession::create(input->session_input(input));
    for (float angle : {33.f,90.f,-1.f}) {
        const auto selected = compare(legacy,input,session,seed,angle);
        require(std::binary_search(selected.begin(),selected.end(),bad) == (angle != 33.f), "Benchy collinear boundary differs from requested behavior");
    }
    replay::closed(session);
}
} // namespace

int main(int argc,char** argv) try {
    require(argc == 2, "provide the bundled 3DBenchy.stl path");
    const auto before = surface_paint_host_memory().stats().used_bytes;
    page_selection_regression::run();contour_compaction_regression::run();graph_replay::bounded_index_capacity();replay::run();
    smart_fill_compatibility(); small_chain(); invalid_guards(); benchy(argv[1]);
    require(surface_paint_host_memory().stats().used_bytes == before, "compatibility regression leaked Host charges");
    std::cout << "Finite zero normals: legacy CPU, Page click and hover compatibility passed\n";
    return 0;
} catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
