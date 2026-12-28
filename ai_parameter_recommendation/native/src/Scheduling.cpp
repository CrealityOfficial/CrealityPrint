#include "parameter_recommendation/Geometry.hpp"
#include <algorithm>
#include <tuple>

namespace Creality { namespace ParameterRecommendation {
int scheduling_priority(const std::string& stage)
{
  if (stage == "mesh_loading" || stage == "light_scan") return 0;
  if (stage == "candidate_adjacency" || stage == "gravity_complete" ||
      stage == "candidate_regions_complete" ||
      stage == "spatial_index") return 1;
  // Common proofs precede the less widely applicable surface/section passes.
  if (stage.rfind("tip_",0)==0 || stage == "close_surface_support" || stage == "bridge" ||
      stage == "circular_extension" || stage == "local_support") return 2;
  if (stage == "progressive_closure" || stage == "core_evidence") return 3;
  if (stage == "thin_band_bridge" || stage == "thin_supported" ||
      stage == "local_slope" || stage == "slope_layer" ||
      stage == "narrow_side") return 4;
  return 5; // area partition, reachability and residual internal-face review
}

bool scheduling_precedes(bool left_scanned, int left_priority,
                         size_t left_dispatch, double left_candidate,
                         size_t left_faces, bool right_scanned,
                         int right_priority, size_t right_dispatch,
                         double right_candidate, size_t right_faces)
{
  auto rank = [](bool scanned, int priority, size_t dispatched,
                 double candidate, size_t faces) {
    const double benefit = scanned
      ? std::min(2., candidate / std::max(1., double(faces) / 100000.)) : 0.;
    return std::make_tuple(scanned, scanned ? priority : 0,
                           double(dispatched) - benefit, faces);
  };
  return rank(left_scanned, left_priority, left_dispatch, left_candidate,
              left_faces) < rank(right_scanned, right_priority, right_dispatch,
                                  right_candidate, right_faces);
}
}}
