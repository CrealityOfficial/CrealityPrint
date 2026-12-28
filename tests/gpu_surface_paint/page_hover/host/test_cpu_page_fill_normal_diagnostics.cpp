#include "../hierarchy/CpuPageRegionSessionReplay.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageFillBatch.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/SourceNormalDiagnostics.hpp"
#include <iostream>
#include <limits>
#include <locale>
#include <sstream>

using namespace Slic3r;
namespace fill = Slic3r::GUI::PageFill;
namespace sparse = fill::cpu_sparse;
namespace replay = Slic3r::GUI::PageHoverTest::cpu_sparse::region_session_replay;
namespace graph_replay = Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay;

namespace {
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }

// Finite source vertices can overflow the float cross product. This remains
// an error after finite zero normals gain legacy-CPU compatibility.
void make_nonfinite_normal(replay::Input& input)
{
    const float x = std::nextafter(1.f, 2.f);
    const float huge = std::numeric_limits<float>::max();
    input.mesh.its.vertices[3] = Vec3f(x, 0.f, 0.f);
    input.mesh.its.vertices[4] = Vec3f(x, huge, 0.f);
    input.mesh.its.vertices[5] = Vec3f(x, 0.f, huge);
}

void check_geometry(const fill::InvalidSourceNormal& failure, const TriangleMesh& mesh)
{
    require(std::string(failure.what()) == "block invalid source normal", "original rejection reason changed");
    require(failure.source_facet == 1u, "reported hit facet instead of offending source facet");
    require(failure.vertex_indices == mesh.its.indices[1], "source vertex indices lost");
    for (int i = 0; i < 3; ++i)
        require(failure.vertices[i] == mesh.its.vertices[3 + i], "source vertices lost precision or changed space");
    require(!failure.normal.allFinite(), "computed rejected normal was substituted");
    require(!failure.raw_cross.allFinite(), "overflowing raw cross missing");
}

std::string line(const fill::InvalidSourceNormal& failure, float angle, const char* origin)
{
    std::ostringstream out;
    fill::write_invalid_source_normal(out, failure, angle, origin);
    return out.str();
}

void check_line(const std::string& text, const char* origin, float angle)
{
    for (const auto* field : {"phase=gpu_paint_invalid_source_normal", "source_facet=1", "index_base=0",
             "coordinate_space=mesh_local", "vertex_indices=(3,4,5)",
             "v0=(1.00000012,0,0)", "v1=(1.00000012,3.40282347e+38,0)", "v2=(1.00000012,0,3.40282347e+38)",
             " normal=", " raw_cross=", "normal_finite=0", "normal_squared_norm="})
        require(text.find(field) != std::string::npos, field);
    require(text.find(std::string("origin=") + origin) != std::string::npos, "failure origin missing");
    require(text.find("fill_angle_deg=" + std::to_string(int(angle))) != std::string::npos, "frozen fill angle missing");
    require(text.find('\n') == std::string::npos, "geometry record must be a single log line");
}

struct DiagnosticInput : replay::Input {
    std::string record;
    uint64_t reported_id = 0;
    uint32_t reported_seed = UINT32_MAX;
    unsigned reports = 0;
    bool geometry_ok = false, callback_failed = false;
    static void report(const void* pointer, const sparse::RegionSession::Request& request,
                       const fill::InvalidSourceNormal& failure) noexcept
    {
        auto& input = *const_cast<DiagnosticInput*>(static_cast<const DiagnosticInput*>(static_cast<const replay::Input*>(pointer)));
        try {
            check_geometry(failure, input.mesh);
            input.geometry_ok = true;
            input.record = line(failure, request.angle, "hover");
            input.reported_id = request.id; input.reported_seed = request.root[0]; ++input.reports;
        } catch (...) { input.callback_failed = true; }
    }
};

void click_batch(float angle)
{
    auto input = std::make_shared<replay::Input>(); make_nonfinite_normal(*input);
    graph_replay::Fixture source(input);
    sparse::GeometryPredicate predicate(input->mesh, angle, {}, false);
    sparse::FillBatchStats stats;
    SurfacePaintHostMemoryScope scope(128ull << 20);
    bool rejected = false;
    try {
        (void)sparse::build_fill_batch(source, 1u,
            [](size_t) { return sparse::FillBatchSeed{0u, {.2f, .3f, .5f}}; },
            3u, SurfacePaintRevision{}, &predicate, stats, [] {});
    } catch (const fill::InvalidSourceNormal& failure) {
        rejected = true; check_geometry(failure, input->mesh);
        const auto text = line(failure, angle, "click"); check_line(text, "click", angle);
        std::cout << text << '\n';
    }
    require(rejected, "fill batch no longer rejects invalid source normal");
    require(input->labels == std::vector<uint32_t>({4u, 4u, 4u}), "failed fill changed original painting");
    require(scope.valid && scope.peak_bytes <= scope.limit_bytes, "diagnostics changed Host ownership/cap");
}

void hover_worker(float angle)
{
    auto input = std::make_shared<DiagnosticInput>(); make_nonfinite_normal(*input);
    auto binding = input->session_input(input);
    binding.invalid_normal_reporter = DiagnosticInput::report;
    auto session = sparse::RegionSession::create(binding);
    auto query = replay::request(angle, 0u);
    const auto id = session->submit(query);
    query.angle = -1.f; // The caller changing its request must not alter worker diagnostics.
    auto lease = replay::await(session, id);
    require(!lease.result().complete && std::string(lease.result().error.data()) == "block invalid source normal",
            "hover diagnostic changed rejection behavior");
    require(input->geometry_ok && !input->callback_failed && input->reports == 1u, "hover exception lost geometry payload");
    require(input->reported_id == id && input->reported_seed == 0u, "hover lost request or hit-facet context");
    check_line(input->record, "hover", angle); std::cout << input->record << '\n';
    require(input->worker != std::this_thread::get_id(), "hover regression did not execute actual worker");
    require(input->labels == std::vector<uint32_t>({4u, 4u, 4u}), "hover changed original painting");
    lease = sparse::RegionSession::Lease{}; replay::closed(session);
}

struct CommaDecimal : std::numpunct<char> { char do_decimal_point() const override { return ','; } };

void locale_and_nonfinite()
{
    replay::Input input; make_nonfinite_normal(input);
    try {
        sparse::GeometryPredicate predicate(input.mesh, 33.f, {}, false);
        (void)predicate.cross(0u, 1u);
        throw std::runtime_error("expected nonfinite normal rejection");
    } catch (const fill::InvalidSourceNormal& failure) {
        std::ostringstream out; out.imbue(std::locale(std::locale::classic(), new CommaDecimal));
        fill::write_invalid_source_normal(out, failure, 33.25f, "click");
        require(out.str().find("v0=(1.00000012,0,0)") != std::string::npos &&
                out.str().find("fill_angle_deg=33.25") != std::string::npos, "locale corrupted geometry values");
    }
    // Finite coordinates can overflow the float cross product. The guard must still reject it.
    const float huge = std::numeric_limits<float>::max();
    input.mesh.its.vertices[3] = Vec3f(0.f, 0.f, 0.f);
    input.mesh.its.vertices[4] = Vec3f(huge, 0.f, 0.f);
    input.mesh.its.vertices[5] = Vec3f(0.f, huge, 0.f);
    bool rejected = false;
    try {
        sparse::GeometryPredicate predicate(input.mesh, 90.f, {}, false); (void)predicate.cross(0u, 1u);
    } catch (const fill::InvalidSourceNormal& failure) {
        rejected = true;
        require(failure.source_facet == 1u && !failure.normal.allFinite(), "nonfinite normal payload lost");
        require(line(failure, 90.f, "click").find("normal_finite=0") != std::string::npos, "nonfinite diagnostic flag lost");
    }
    require(rejected, "nonfinite computed normal accepted");
}

void valid_hover()
{
    auto input = std::make_shared<DiagnosticInput>();
    auto binding = input->session_input(input); binding.invalid_normal_reporter = DiagnosticInput::report;
    auto session = sparse::RegionSession::create(binding);
    auto result = replay::await(session, session->submit(replay::request(33.f)));
    replay::exact(result.result(), input, 33.f);
    require(input->reports == 0u && !input->callback_failed, "valid geometry emitted failure diagnostics");
    result = sparse::RegionSession::Lease{}; replay::closed(session);
}
} // namespace

int main() try {
    const auto before = surface_paint_host_memory().stats().used_bytes;
    for (float angle : {33.f, 90.f}) { click_batch(angle); hover_worker(angle); }
    locale_and_nonfinite(); valid_hover();
    require(surface_paint_host_memory().stats().used_bytes == before, "diagnostic regression leaked Host charges");
    std::cout << "Fill normal diagnostics: production batch/hover, frozen context, precision, nonfinite rejection and retained painting passed\n";
    return 0;
} catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
