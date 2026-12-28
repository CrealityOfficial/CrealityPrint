#include "parameter_recommendation/Geometry.hpp"
#include "FixtureMesh.hpp"
#include <algorithm>
#include <stdexcept>

using namespace Creality::ParameterRecommendation;

void run_edge_index_regressions()
{
  for (int variant = 0; variant < 4; ++variant) {
    auto mesh = NativeFixture::bridge(20);
    if (variant == 1) mesh.faces.push_back(mesh.faces.front()); // non-manifold
    if (variant == 2) mesh.faces.pop_back();                    // open shell
    if (variant == 3) mesh.faces.emplace_back(0, 0, 1);         // repeated edge
    Interrupt stop;
    mesh.adjacency(stop);
    if (!mesh.edge_index_ready) throw std::runtime_error("Missing face-edge index");
    uint32_t random = 0x42;
    for (int sample = 0; sample < 100; ++sample) {
      std::vector<uint32_t> members;
      for (uint32_t f = 0; f < mesh.faces.size(); ++f) {
        random = 1664525u * random + 1013904223u;
        if (sample == 1 || sample > 1 && (random >> 28) < 7) members.push_back(f);
      }
      if (!members.empty()) members.push_back(members.front());
      std::reverse(members.begin(), members.end());
      for (bool boundary_only : {false, true}) {
        // Independent oracle is the old whole-mesh scan, including repeated
        // incident faces and exact original edge ordering.
        std::vector<uint32_t> expected;
        for (uint32_t id = 0; id < mesh.edges.size(); ++id) {
          size_t count = 0;
          for (auto f : mesh.edges[id].faces)
            count += std::find(members.begin(), members.end(), f) != members.end();
          if (boundary_only ? count == 1 : count > 0) expected.push_back(id);
        }
        if (mesh.region_edges(members, boundary_only, stop) != expected)
          throw std::runtime_error("Indexed edges differ from full-scan oracle");
        mesh.edge_index_ready = false;
        if (mesh.region_edges(members, boundary_only, stop) != expected)
          throw std::runtime_error("Unindexed mesh fallback differs from full scan");
        mesh.edge_index_ready = true;
      }
    }
    stop.stop = true;
    bool interrupted = false;
    try { mesh.region_edges({0}, true, stop); }
    catch (const Interrupted&) { interrupted = true; }
    if (!interrupted) throw std::runtime_error("Edge query ignores external stop");
  }
}
