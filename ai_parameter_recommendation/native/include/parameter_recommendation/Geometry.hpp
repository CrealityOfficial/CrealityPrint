#pragma once
#include "Contract.hpp"
#include <Eigen/Core>
#include <Eigen/Geometry>
#include <atomic>
#include <array>
#include <chrono>
#include <clipper2/clipper.h>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace Creality {
namespace ParameterRecommendation {
using Vec2 = Eigen::Vector2d;
using Vec3 = Eigen::Vector3d;
using Face = Eigen::Matrix<uint32_t, 3, 1>;
using Clock = std::chrono::steady_clock;
class RegionExecutor {
public:
  explicit RegionExecutor(unsigned threads);
  ~RegionExecutor();
  void execute(const std::function<void()>& work) const;
  void for_each(size_t count,const std::function<void(size_t)>& work) const;
  unsigned threads() const;
  Json statistics() const;
private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};
struct Interrupt
{
  std::atomic<bool> stop{ false }, cancel{ false };
  std::shared_ptr<RegionExecutor> executor;
  Clock::time_point deadline = Clock::time_point::max();
  bool requested() const
  {
    return stop.load() || cancel.load() || Clock::now() >= deadline;
  }
  void check() const;
};
struct Interrupted : std::exception
{
  const char* what() const noexcept override
  {
    return "geometry interrupted at checkpoint";
  }
};
struct Edge
{
  uint32_t a = 0, b = 0;
  std::vector<uint32_t> faces;
};
struct Mesh
{
  std::vector<Vec3> vertices, normals, centers;
  std::vector<Face> faces;
  std::vector<double> areas;
  std::vector<Edge> edges;
  std::vector<std::array<uint32_t, 3>> face_edges;
  bool edge_index_ready = false;
  std::vector<std::vector<uint32_t>> adjacent;
  std::vector<std::vector<uint32_t>> vertex_neighbors;
  std::vector<uint32_t> face_components;
  std::vector<std::vector<uint32_t>> component_faces;
  Vec3 lower = Vec3::Zero(), upper = Vec3::Zero();
  bool watertight = false, orientation_positive = false;
  double signed_volume = 0;
  Vec3 volume_center = Vec3::Zero();
  std::string vertices_hash, faces_hash;
  static Mesh load(const fs::path& snapshot,
                   const std::string& id,
                   size_t expected_faces,
                   const Interrupt& interrupt);
  void prepare(const Interrupt& interrupt,
               const std::function<void(size_t)>& prepared_chunk = {});
  void adjacency(const Interrupt& interrupt);
  // Same edge IDs/order as a full scan, restricted to incident region faces.
  std::vector<uint32_t> region_edges(const std::vector<uint32_t>& members,
                                     bool boundary_only,
                                     const Interrupt& interrupt) const;
};
class SpatialQueries
{
public:
  SpatialQueries(const Mesh& mesh, const Interrupt& interrupt);
  ~SpatialQueries();
  SpatialQueries(const SpatialQueries&) = delete;
  SpatialQueries& operator=(const SpatialQueries&) = delete;
  std::vector<std::pair<double, uint32_t>> ray_hits(
    const Vec3& origin,
    const Vec3& direction) const;
  bool inside(const Vec3& point) const;
  bool blocked_to_bed(const Vec3& point,
                      double bed,
                      double epsilon = 0.03) const;
  double unsupported_share(const std::vector<uint32_t>& region,
                           double depth,
                           double xy_per_z,
                           size_t count,
                           const Interrupt& interrupt) const;

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};
using Paths = Clipper2Lib::PathsD;
struct LayerSectionCache
{
  std::mutex mutex;
  std::unordered_map<double, std::shared_ptr<const Paths>> sections;
  size_t points = 0;
};
struct LayerSectionIndex
{
  std::vector<std::pair<double, uint32_t>> low_z;
  std::vector<double> high_z;
  // Exact rejection bounds for consecutive low_z entries, not a coarser mesh.
  static constexpr size_t BlockSize = 256;
  std::vector<double> block_high_z;
  std::vector<double> vertex_z;
  std::shared_ptr<LayerSectionCache> full_sections;
};
class LayerSections
{
public:
  LayerSections(const Mesh& mesh,
                const Interrupt& interrupt,
                const SpatialQueries* spatial = nullptr,
                const std::vector<uint32_t>* face_subset = nullptr,
                std::shared_ptr<const LayerSectionIndex> index = {});
  static std::shared_ptr<const LayerSectionIndex> build_index(
    const Mesh&, const Interrupt&, const std::vector<uint32_t>* = nullptr);
  Paths at(double z);
  void set_roi(const std::vector<uint32_t>& faces,double margin);
  Paths projection(const std::vector<uint32_t>& faces) const;
  static double area(const Paths& polygons);
  static Paths intersect(const Paths& a, const Paths& b);
  static Paths subtract(const Paths& a, const Paths& b);
  static Paths expand(const Paths& paths, double delta);

private:
  const Mesh& m_mesh;
  const Interrupt& m_interrupt;
  std::unordered_map<int64_t, Paths> m_cache;
  std::shared_ptr<const LayerSectionIndex> m_index;
  const SpatialQueries* m_spatial;
  std::unique_ptr<SpatialQueries> m_owned_spatial;
  std::unordered_map<int64_t, std::string> m_failed;
  std::array<double,4> m_roi{};
  bool m_has_roi=false;
};
Paths
repair_layer_section(const std::vector<std::pair<Vec2, Vec2>>&,
                     double,
                     const SpatialQueries&,
                     const Interrupt&);
struct Region
{
  std::string kind = "near_horizontal", stage = "unprocessed";
  std::vector<uint32_t> faces;
  double area = 0, retained = 0, pending = 0, height_p90 = 0, resultant = 0,
         spread = 0;
  double reachable = -1;
  bool suspended_start = false;
  // Positive morphology evidence is terminal; later exclusion heuristics
  // must not turn a confirmed support candidate into a safe surface.
  bool required_by_morphology = false;
  // Same stages as Python's face-state ledger: 0 unprocessed, 1 independent
  // checks, 2 core-complete, 3 final. Pending never masquerades as retained.
  unsigned evidence_stage = 0;
  double raw_area = 0;
  Json checks = Json::object();
};
struct ObjectEvidence
{
  std::string instance_id, stage = "not_started", error;
  size_t scanned_faces = 0, total_faces = 0;
  double footprint = 0, candidate_area = 0;
  bool scan_complete = false, tip_scan_complete = false,
       supplemental_complete = false, complete = false, gravity_triggered = false;
  std::vector<Region> regions;
  Json stage_progress = Json::object();
  Json parameters = Json::object(), decisions = Json::object();
  Json to_json() const;
};
using Publish = std::function<void(const ObjectEvidence&)>;
class EvidenceLedger;
// Called only by the object owner, outside the shared TBB arena and publication
// lock. A queued object retains all mesh/region intermediates while yielding.
using Schedule = std::function<void(const ObjectEvidence&, const char*)>;
int scheduling_priority(const std::string& stage);
bool scheduling_precedes(bool left_scanned, int left_priority,
                         size_t left_dispatch, double left_candidate,
                         size_t left_faces, bool right_scanned,
                         int right_priority, size_t right_dispatch,
                         double right_candidate, size_t right_faces);
void review_region_jobs(ObjectEvidence&,const Mesh&,const Json&,const Json&,const SpatialQueries&,const Interrupt&,const Publish&,const Schedule& = {},const std::shared_ptr<EvidenceLedger>& = {});
double
weighted_percentile(std::vector<std::pair<double, double>> values, double q);
std::vector<Region>
connected_regions(const Mesh&,
                  const std::vector<uint8_t>&,
                  const std::string&,
                  const Interrupt&);
std::vector<Region>
connected_regions_sparse(const Mesh&,
                         std::vector<uint32_t>,
                         const std::string&,
                         const Interrupt&);
void
update_shape(Region&, const Mesh&);
struct FilterResult
{
  std::vector<uint32_t> safe_faces;
  Json evidence = Json::object();
  bool verified = true;
  // Independent positive proof for the entire input region. Empty safe_faces
  // alone means "continue checking", never "confirmed support".
  bool retain_region = false;
};
FilterResult tip_morphology_filter(const Mesh&,const Region&,const Json&,
                                   const Json&,const Interrupt&);
FilterResult
local_slope_filter(const Mesh&,
                   const Region&,
                   const Json&,
                   const Json&,
                   const SpatialQueries&,
                   LayerSections&,
                   const Interrupt&);
FilterResult
narrow_side_filter(const Mesh&,
                   const Region&,
                   const Json&,
                   LayerSections&,
                   const Interrupt&);
FilterResult
layer_closure_filter(const Mesh&,
                     const Region&,
                     const Json&,
                     const Json&,
                     LayerSections&,
                     const Interrupt&);
FilterResult
slope_layer_filter(const Mesh&,
                   const Region&,
                   const Json&,
                   const Json&,
                   LayerSections&,
                   const Interrupt&);
FilterResult
circular_extension_filter(const Mesh&,
                          const Region&,
                          const Json&,
                          const Json&,
                          const Interrupt&);
FilterResult
thin_supported_filter(const Mesh&,
                      const Region&,
                      const Json&,
                      const Json&,
                      LayerSections&,
                      const Interrupt&);
void
prepare_tip_regions(std::vector<Region>&,
                    const Mesh&,
                    const Json&,
                    const Json&,
                    const Interrupt&);
void
add_ridge_regions(std::vector<Region>&,
                  const Mesh&,
                  const Json&,
                  const Json&,
                  const SpatialQueries&,
                  const Interrupt&);
FilterResult
internal_face_filter(const Mesh&,
                     const Region&,
                     const Json&,
                     const SpatialQueries&,
                     const Interrupt&);
FilterResult
bridge_cover_filter(const Mesh&,
                    const Region&,
                    const Json&,
                    LayerSections&,
                    const Interrupt&);
FilterResult
thin_band_filter(const Mesh&,
                 const Region&,
                 const Json&,
                 const Json&,
                 LayerSections&,
                 const Interrupt&);
Json
bridge_partial_partition(const Mesh&,
                         const Region&,
                         const Json&,
                         LayerSections&,
                         const Interrupt&);
Json
tip_shape(const Mesh&, const Region&, double, const Json&, const Interrupt&);
ObjectEvidence
analyze_object(const fs::path& snapshot,
               const std::string& id,
               size_t face_count,
               const Json& context,
               const Json& assets,
               const Interrupt&,
               const Publish&,
               const Schedule& = {},
               const std::shared_ptr<EvidenceLedger>& = {});
void
recommend_object(ObjectEvidence&, const Json& context, const Json& assets);
Json evidence_summary(const ObjectEvidence&);
Json
aggregate_objects(const Json& request,
                  const Json& plan,
                  const std::vector<ObjectEvidence>& rows,
                  const Json& aliases,
                  const Json& assets);
}
}
