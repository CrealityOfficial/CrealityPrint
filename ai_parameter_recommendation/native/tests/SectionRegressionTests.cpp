#include "FixtureMesh.hpp"
#include <future>
#include <numeric>
#include <stdexcept>
#include <thread>

namespace {
using namespace Creality::ParameterRecommendation;
void require(bool value, const char* text)
{
  if (!value)
    throw std::runtime_error(text);
}
std::vector<Vec2> rectangle(double radius, size_t subdivisions)
{
  const std::array<Vec2, 4> corners = {Vec2(-radius, -radius),
    Vec2(radius, -radius), Vec2(radius, radius), Vec2(-radius, radius)};
  std::vector<Vec2> points;
  for (size_t side = 0; side < 4; ++side)
    for (size_t i = 0; i < subdivisions; ++i)
      points.push_back(corners[side] +
        (corners[(side + 1) % 4] - corners[side]) * double(i) / subdivisions);
  return points;
}
Mesh prism(bool hole, size_t subdivisions)
{
  const auto outer = rectangle(10., subdivisions), inner = rectangle(5., subdivisions);
  const uint32_t n = uint32_t(outer.size());
  Mesh mesh;
  for (double z : {0., 2.}) {
    for (const auto& p : outer) mesh.vertices.emplace_back(p.x(), p.y(), z);
    if (hole)
      for (const auto& p : inner) mesh.vertices.emplace_back(p.x(), p.y(), z);
  }
  auto quad = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    mesh.faces.emplace_back(a, b, c); mesh.faces.emplace_back(a, c, d);
  };
  const uint32_t top = hole ? 2 * n : n;
  for (uint32_t i = 0; i < n; ++i) {
    const auto j = (i + 1) % n;
    quad(i, j, top + j, top + i);
    if (hole) {
      quad(n + i, top + n + i, top + n + j, n + j);
      quad(top + i, top + j, top + n + j, top + n + i);
      quad(i, n + i, n + j, j);
    }
  }
  if (!hole) {
    const auto bottom_center = uint32_t(mesh.vertices.size());
    mesh.vertices.emplace_back(0., 0., 0.);
    const auto top_center = uint32_t(mesh.vertices.size());
    mesh.vertices.emplace_back(0., 0., 2.);
    for (uint32_t i = 0; i < n; ++i) {
      const auto j = (i + 1) % n;
      mesh.faces.emplace_back(j, i, bottom_center);
      mesh.faces.emplace_back(top + i, top + j, top_center);
    }
  }
  return mesh;
}
void prepare(Mesh& mesh, const Interrupt& stop)
{
  mesh.lower = mesh.upper = mesh.vertices.front();
  for (const auto& v : mesh.vertices) {
    mesh.lower = mesh.lower.cwiseMin(v); mesh.upper = mesh.upper.cwiseMax(v);
  }
  mesh.prepare(stop); mesh.adjacency(stop);
}
}

void run_section_regressions(const Creality::ParameterRecommendation::fs::path& assets)
{
  using namespace Creality::ParameterRecommendation;
  Interrupt stop;
  stop.deadline = Clock::now() + std::chrono::seconds(60);
  for (bool hole : {false, true}) {
    auto mesh = prism(hole, 200);
    prepare(mesh, stop);
    require(mesh.watertight && mesh.orientation_positive, "Section fixture is a closed positive solid");
    SpatialQueries solid(mesh, stop);
    LayerSections sections(mesh, stop, &solid);
    std::vector<uint32_t> all(mesh.faces.size());
    std::iota(all.begin(), all.end(), 0);
    sections.set_roi(all, 0.);
    require(std::abs(LayerSections::area(sections.at(1.)) - (hole ? 300. : 400.)) < 1e-5,
      "Dense >512-segment closed section preserves solid and holes inside ROI");
    sections.set_roi({0}, 2.);
    require(std::abs(LayerSections::area(sections.at(1.)) - 4.2) < 1e-5,
      "ROI clips a closed section without inventing open boundaries");
    std::vector<std::pair<Vec2, Vec2>> lines;
    for (const auto radius : (hole ? std::vector<double>{10., 5.} : std::vector<double>{10.})) {
      const auto points = rectangle(radius, 200);
      for (size_t i = 0; i < points.size(); ++i)
        lines.emplace_back(points[i], points[(i + 1) % points.size()]);
    }
    require(lines.size() > 512, "Exercise actual repair above the former limit");
    const auto repaired = repair_layer_section(lines, 1., solid, stop);
    require(std::abs(LayerSections::area(repaired) - (hole ? 300. : 400.)) < 1e-5,
      "Incremental exact repair continues beyond 512 segments with correct holes");
  }
  {
    auto mesh = prism(false, 1), upper = prism(false, 1);
    const auto offset = uint32_t(mesh.vertices.size());
    for (auto p : upper.vertices) {
      p.z() += 3.; mesh.vertices.push_back(p);
    }
    const auto first_face = mesh.faces.size();
    for (auto f : upper.faces) {
      f.array() += offset; mesh.faces.push_back(f);
    }
    prepare(mesh, stop);
    SpatialQueries queries(mesh, stop);
    std::vector<uint32_t> subset;
    for (uint32_t f = uint32_t(first_face); f < mesh.faces.size(); ++f)
      subset.push_back(f);
    LayerSections sections(mesh, stop, &queries, &subset);
    sections.set_roi(subset, 0.);
    require(std::abs(LayerSections::area(sections.at(1.)) - 400.) < 1e-5,
      "Component-only section preserves material supplied by another solid shell");
  }
  auto box = prism(false, 1); prepare(box, stop); SpatialQueries solid(box, stop);
  std::vector<std::pair<Vec2, Vec2>> crossing;
  for (size_t i = 0; i < 1024; ++i) {
    const double p = -9. + 18. * i / 1024;
    crossing.emplace_back(Vec2(p, -9.), Vec2(p, 9.));
    crossing.emplace_back(Vec2(-9., p), Vec2(9., p));
  }
  Interrupt cancel;
  std::promise<void> entered;
  auto worker = std::async(std::launch::async, [&] {
    entered.set_value();
    try { repair_layer_section(crossing, 1., solid, cancel); return false; }
    catch (const Interrupted&) { return true; }
  });
  entered.get_future().wait();
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  const auto begin = Clock::now(); cancel.stop = true;
  const auto ready = worker.wait_for(std::chrono::seconds(2));
  require(ready == std::future_status::ready && worker.get(),
    "Stop interrupts large in-flight exact repair between segment insertions");
  require(std::chrono::duration<double>(Clock::now() - begin).count() < 1.,
    "Section refinement does not delay stop cleanup");

  const auto cfg = read_json(assets / "mesh_analysis.v1.json");
  for (double span : {8., 40.}) {
    auto mesh = NativeFixture::bridge(span, false); prepare(mesh, stop);
    Region region;
    for (uint32_t f = 0; f < mesh.faces.size(); ++f)
      if (mesh.normals[f].z() < -.99 && mesh.centers[f].z() > 7.) {
        region.faces.push_back(f); region.area += mesh.areas[f];
      }
    SpatialQueries spatial(mesh, stop); LayerSections sections(mesh, stop, &spatial);
    auto quota = cfg;
    quota["roof_fallback_region_budget_seconds"] = 0.;
    quota["roof_fallback_event_budget"] = 0;
    const auto result = layer_closure_filter(mesh, region, quota,
      Json{{"layer_height_mm", .2}}, sections, stop);
    if (!result.verified || result.evidence.value("closure_checked_layers", 0) == 0)
      throw std::runtime_error(result.evidence.dump());
    require(result.evidence.value("closure_reason", std::string()) != "verification_time_budget" &&
      result.evidence.value("closure_reason", std::string()) != "event_budget" &&
      (span != 40. || result.safe_faces.empty()),
      "Closure continues beyond former work quotas without accepting excessive spans");
  }
  bool rounding_exercised = false;
  std::vector<std::tuple<double, bool, bool>> bridge_cases = {
    {40.12345671, false, false}, {8.12345671, true, false}};
  for (size_t phase = 0; phase < 9; ++phase)
    bridge_cases.emplace_back(8.12345671 + phase * 1e-8, false, true);
  for (const auto& spec : bridge_cases)
    for (double offset : {0., 100.031415927}) {
    auto mesh = NativeFixture::bridge(std::get<0>(spec), std::get<1>(spec));
    for (auto& p : mesh.vertices) {
      p.z() += .134 * p.y() / 8.; p.y() *= 1.0123456789;
      p.x() += offset; p.y() += .731 * offset;
    }
    prepare(mesh, stop);
    Region region;
    for (uint32_t i = 0; i < mesh.faces.size(); ++i)
      if (mesh.normals[i].z() < -.99 && mesh.centers[i].z() > 7.) {
        region.faces.push_back(i); region.area += mesh.areas[i];
      }
    SpatialQueries queries(mesh, stop); LayerSections sections(mesh, stop, &queries);
    const auto result = bridge_cover_filter(mesh, region, cfg, sections, stop);
    require(!result.safe_faces.empty() == std::get<2>(spec),
      "Grid rounding preserves short bridges without accepting long or one-sided spans");
    if (std::get<2>(spec)) {
      require(result.evidence.value("path_height_checked", false), "Sloped bridge checks actual path height");
      rounding_exercised |= result.evidence.value("projected_overlap_mm2", 0.) > 1e-7;
    }
  }
  require(rounding_exercised, "Bridge fixture reproduces area rounding beyond old fixed epsilon");
}
