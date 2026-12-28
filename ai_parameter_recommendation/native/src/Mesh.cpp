#include "parameter_recommendation/Geometry.hpp"
#include <algorithm>
#include <fstream>
#include <limits>
#include <numeric>
#include <unordered_set>
#include <stdexcept>
#include <tbb/parallel_sort.h>

namespace Creality {
namespace ParameterRecommendation {
void
Interrupt::check() const
{
  if (requested())
    throw Interrupted();
}
namespace {
template<class T>
size_t
count(const Json& value, const char* name, size_t bytes)
{
  if (!value.contains(name) ||
      !value[name].is_number_unsigned() && !value[name].is_number_integer())
    throw std::invalid_argument("Invalid mesh count");
  const auto n = value[name].get<int64_t>();
  if (n < 1 || uint64_t(n) > std::numeric_limits<uint32_t>::max() ||
      uint64_t(n) > std::numeric_limits<size_t>::max() / bytes)
    throw std::invalid_argument("Mesh size overflow");
  return size_t(n);
}
}
Mesh
Mesh::load(const fs::path& snapshot,
           const std::string& id,
           size_t expected_faces,
           const Interrupt& stop)
{
  stop.check();
  const auto meta = read_json(snapshot / "metadata.json");
  if (meta.value("coordinate_frame", std::string()) != "build_plate_mm" ||
      meta.at("instance_uid") != id)
    throw std::invalid_argument("Snapshot pose/instance mismatch");
  const auto nv = count<double>(meta, "vertex_count", 24),
             nf = count<uint32_t>(meta, "face_count", 12);
  if (nv < 3 || nf != expected_faces)
    throw std::invalid_argument("Snapshot/object face count mismatch");
  const auto vpath = snapshot / "vertices.f64le",
             fpath = snapshot / "faces.u32le";
  if (fs::file_size(vpath) != nv * 24 || fs::file_size(fpath) != nf * 12)
    throw std::invalid_argument("Mesh binary size mismatch");
  Mesh mesh;
  mesh.vertices_hash = sha256_file(vpath);
  stop.check();
  mesh.faces_hash = sha256_file(fpath);
  stop.check();
  if (meta.contains("vertices_sha256") &&
      meta["vertices_sha256"] != mesh.vertices_hash)
    throw std::invalid_argument("Vertex hash mismatch");
  if (meta.contains("faces_sha256") && meta["faces_sha256"] != mesh.faces_hash)
    throw std::invalid_argument("Face hash mismatch");
  mesh.vertices.resize(nv);
  mesh.faces.resize(nf);
  std::ifstream vfile(vpath, std::ios::binary), ffile(fpath, std::ios::binary);
  mesh.lower = Vec3::Constant(std::numeric_limits<double>::infinity());
  mesh.upper = -mesh.lower;
  for (size_t i = 0; i < nv; ++i) {
    if ((i & 4095) == 0)
      stop.check();
    vfile.read(reinterpret_cast<char*>(mesh.vertices[i].data()), 24);
    if (!vfile || !mesh.vertices[i].allFinite())
      throw std::invalid_argument("Nonfinite/truncated mesh vertex");
    mesh.lower = mesh.lower.cwiseMin(mesh.vertices[i]);
    mesh.upper = mesh.upper.cwiseMax(mesh.vertices[i]);
  }
  for (size_t i = 0; i < nf; ++i) {
    if ((i & 8191) == 0)
      stop.check();
    ffile.read(reinterpret_cast<char*>(mesh.faces[i].data()), 12);
    if (!ffile || mesh.faces[i].maxCoeff() >= nv)
      throw std::invalid_argument("Invalid/truncated triangle index");
  }
  return mesh;
}
void
Mesh::prepare(const Interrupt& stop,
              const std::function<void(size_t)>& prepared_chunk)
{
  const auto n = faces.size();
  areas.resize(n);
  normals.resize(n);
  centers.resize(n);
  signed_volume = 0;
  Vec3 weighted = Vec3::Zero(), reference = Vec3::Zero();
  for (const auto& v : vertices)
    reference += v;
  reference /= double(vertices.size());
  // Bounded chunks make external stop independent of mesh size.
  for (size_t i = 0; i < n; ++i) {
    if (i && (i % 65536) == 0 && prepared_chunk)
      prepared_chunk(i);
    if ((i & 4095) == 0)
      stop.check();
    const auto& f = faces[i];
    const auto& a = vertices[f[0]];
    const auto& b = vertices[f[1]];
    const auto& c = vertices[f[2]];
    const Vec3 cross = (b - a).cross(c - a);
    const double length = cross.norm();
    areas[i] = length * .5;
    normals[i] = length > 1e-18 ? Vec3(cross / length) : Vec3::Zero();
    centers[i] = (a + b + c) / 3.;
    const Vec3 ar = a - reference, br = b - reference, cr = c - reference;
    const double volume = ar.dot(br.cross(cr)) / 6.;
    signed_volume += volume;
    weighted += volume * (ar + br + cr) / 4.;
  }
  if (prepared_chunk)
    prepared_chunk(n);
  if (std::accumulate(areas.begin(), areas.end(), 0.) <= 1e-12)
    throw std::invalid_argument("Mesh has no finite nondegenerate surface");
  orientation_positive = signed_volume > 1e-12;
  if (std::abs(signed_volume) > 1e-12)
    volume_center = reference + weighted / signed_volume;
}
void
Mesh::adjacency(const Interrupt& stop)
{
  struct Entry
  {
    uint64_t key;
    uint32_t face;
  };
  std::vector<Entry> entries;
  entries.reserve(faces.size() * 3);
  for (size_t i = 0; i < faces.size(); ++i) {
    if ((i & 4095) == 0)
      stop.check();
    const auto& f = faces[i];
    for (int k = 0; k < 3; ++k) {
      const uint32_t a = f[k], b = f[(k + 1) % 3];
      entries.push_back(
        { uint64_t(std::min(a, b)) << 32 | std::max(a, b), uint32_t(i) });
    }
  }
  stop.check();
  auto sort_edges=[&]{tbb::parallel_sort(
    entries.begin(), entries.end(), [](const auto& a, const auto& b) {
      return a.key < b.key || a.key == b.key && a.face < b.face;
    });};
  if(stop.executor)stop.executor->execute(sort_edges);else sort_edges();
  stop.check();
  edge_index_ready = false;
  face_edges.resize(faces.size());
  std::vector<uint8_t> edge_counts(faces.size(), 0);
  adjacent.resize(faces.size());
  vertex_neighbors.resize(vertices.size());
  edges.reserve(entries.size() / 2);
  watertight = true;
  for (size_t i = 0; i < entries.size();) {
    if ((i & 4095) == 0)
      stop.check();
    const auto key = entries[i].key;
    Edge e;
    e.a = uint32_t(key >> 32);
    e.b = uint32_t(key);
    do {
      e.faces.push_back(entries[i++].face);
    } while (i < entries.size() && entries[i].key == key);
    if (e.faces.size() != 2)
      watertight = false;
    if (e.faces.size() == 2) {
      auto orientation = [&](uint32_t face) {
        const auto& f = faces[face];
        for (int k = 0; k < 3; ++k)
          if (f[k] == e.a && f[(k + 1) % 3] == e.b)
            return 1;
        return -1;
      };
      if (orientation(e.faces[0]) == orientation(e.faces[1]))
        watertight = false;
    }
    vertex_neighbors[e.a].push_back(e.b);
    vertex_neighbors[e.b].push_back(e.a);
    for (auto f : e.faces)
      face_edges[f][edge_counts[f]++] = uint32_t(edges.size());
    if (e.faces.size() == 2) {
      adjacent[e.faces[0]].push_back(e.faces[1]);
      adjacent[e.faces[1]].push_back(e.faces[0]);
    }
    edges.push_back(std::move(e));
  }
  edge_index_ready = true;
  face_components.assign(faces.size(),UINT32_MAX);
  for(uint32_t seed=0;seed<faces.size();++seed){
    if((seed&4095)==0)stop.check();if(face_components[seed]!=UINT32_MAX)continue;
    const auto component=uint32_t(component_faces.size());component_faces.emplace_back();auto& members=component_faces.back();members.push_back(seed);face_components[seed]=component;
    for(size_t at=0;at<members.size();++at){if((at&4095)==0)stop.check();for(auto other:adjacent[members[at]])if(face_components[other]==UINT32_MAX){face_components[other]=component;members.push_back(other);}}
  }
}
std::vector<uint32_t>
Mesh::region_edges(const std::vector<uint32_t>& members,
                   bool boundary_only,
                   const Interrupt& stop) const
{
  stop.check();
  std::vector<uint32_t> sorted = members;
  std::sort(sorted.begin(), sorted.end());
  sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
  std::vector<uint32_t> candidates;
  if (edge_index_ready && face_edges.size() == faces.size()) {
    candidates.reserve(sorted.size() * 3);
    for (auto f : sorted) {
      if ((candidates.size() & 1023) == 0) stop.check();
      const auto& ids = face_edges.at(f);
      candidates.insert(candidates.end(), ids.begin(), ids.end());
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
  } else {
    // Also support manually constructed internal meshes without the index.
    candidates.resize(edges.size());
    std::iota(candidates.begin(), candidates.end(), uint32_t(0));
  }
  std::vector<uint32_t> result;
  for (auto id : candidates) {
    if ((id & 1023) == 0) stop.check();
    size_t count = 0;
    for (auto f : edges[id].faces)
      count += std::binary_search(sorted.begin(), sorted.end(), f);
    if (boundary_only ? count == 1 : count > 0) result.push_back(id);
  }
  return result;
}
double
weighted_percentile(std::vector<std::pair<double, double>> values, double q)
{
  if (values.empty())
    return 0;
  std::stable_sort(
    values.begin(), values.end(), [](const auto& a, const auto& b) {
      return a.first < b.first;
    });
  double sum = 0;
  for (const auto& v : values)
    sum += v.second;
  const double target = std::clamp(q, 0., 1.) * sum;
  double accumulated = 0;
  for (const auto& v : values) {
    accumulated += v.second;
    if (accumulated >= target)
      return v.first;
  }
  return values.back().first;
}
std::vector<Region>
connected_regions(const Mesh& mesh,
                  const std::vector<uint8_t>& mask,
                  const std::string& kind,
                  const Interrupt& stop)
{
  std::vector<uint8_t> seen(mask.size(), 0);
  std::vector<Region> result;
  for (uint32_t seed = 0; seed < mask.size(); ++seed) {
    if ((seed & 4095) == 0)
      stop.check();
    if (!mask[seed] || seen[seed])
      continue;
    Region r;
    r.kind = kind;
    r.faces.push_back(seed);
    seen[seed] = 1;
    for (size_t at = 0; at < r.faces.size(); ++at) {
      if ((at & 1023) == 0)
        stop.check();
      const auto face = r.faces[at];
      for (const auto neighbor : mesh.adjacent[face])
        if (mask[neighbor] && !seen[neighbor]) {
          seen[neighbor] = 1;
          r.faces.push_back(neighbor);
        }
    }
    update_shape(r, mesh);
    result.push_back(std::move(r));
  }
  return result;
}
std::vector<Region>
connected_regions_sparse(const Mesh& mesh,
                         std::vector<uint32_t> faces,
                         const std::string& kind,
                         const Interrupt& stop)
{
  stop.check();
  // Dense regions still benefit from contiguous masks; use sparse storage
  // only when a local split would otherwise scan many unrelated faces.
  if (faces.size() > mesh.faces.size() / 8) {
    std::vector<uint8_t> mask(mesh.faces.size(), 0);
    for (size_t i = 0; i < faces.size(); ++i) {
      if ((i & 1023) == 0)
        stop.check();
      mask[faces[i]] = 1;
    }
    return connected_regions(mesh, mask, kind, stop);
  }
  std::sort(faces.begin(), faces.end());
  faces.erase(std::unique(faces.begin(), faces.end()), faces.end());
  std::unordered_set<uint32_t> remaining;
  remaining.reserve(faces.size());
  for (size_t i = 0; i < faces.size(); ++i) {
    if ((i & 1023) == 0)
      stop.check();
    remaining.insert(faces[i]);
  }
  std::vector<Region> result;
  // Sorted seeds and unchanged adjacency traversal preserve the dense-mask
  // implementation's component and face order, including area accumulation.
  for (size_t i = 0; i < faces.size(); ++i) {
    if ((i & 1023) == 0)
      stop.check();
    const auto seed = faces[i];
    if (!remaining.erase(seed))
      continue;
    Region r;
    r.kind = kind;
    r.faces.push_back(seed);
    for (size_t at = 0; at < r.faces.size(); ++at) {
      if ((at & 1023) == 0)
        stop.check();
      for (const auto neighbor : mesh.adjacent[r.faces[at]])
        if (remaining.erase(neighbor))
          r.faces.push_back(neighbor);
    }
    update_shape(r, mesh);
    result.push_back(std::move(r));
  }
  return result;
}
void
update_shape(Region& r, const Mesh& mesh)
{
  r.area = 0;
  Vec3 sum = Vec3::Zero();
  std::vector<std::pair<double, double>> heights, angles;
  for (const auto f : r.faces) {
    r.area += mesh.areas[f];
    sum += mesh.areas[f] * mesh.normals[f];
    heights.emplace_back(mesh.centers[f].z() - mesh.lower.z(), mesh.areas[f]);
  }
  const double length = sum.norm();
  r.resultant = r.area > 0 ? length / r.area : 0;
  Vec3 mean = length > 0 ? Vec3(sum / length) : Vec3::Zero();
  for (const auto f : r.faces)
    angles.emplace_back(
      std::acos(std::clamp(mesh.normals[f].dot(mean), -1., 1.)) * 180. /
        3.141592653589793,
      mesh.areas[f]);
  r.spread = weighted_percentile(std::move(angles), .9);
  r.height_p90 = weighted_percentile(std::move(heights), .9);
  r.pending = r.area;
  r.raw_area = r.area;
}
Json
ObjectEvidence::to_json() const
{
  const auto proof = evidence_summary(*this);
  const double retained = proof.at("retained_area_mm2"),
               pending = proof.at("pending_area_mm2");
  Json out = { { "parameters", parameters },
               { "decisions", decisions },
               { "computation",
                 { { "all_complete", complete },
                   { "evidence_available", !parameters.empty() },
                   { "switch_evidence_sufficient", decisions.contains("enable_support") &&
                       decisions.at("enable_support").value("action",std::string())=="recommend" },
                   { "evidence", proof },
                   { "stage_progress", stage_progress } } },
               { "stage", stage },
               { "area_summary",
                 { { "candidate_mm2", proof.at("candidate_area_mm2") },
                   { "eligible_retained_mm2", retained },
                   { "eligible_pending_mm2", pending },
                   { "parallel_pending_area_mm2", proof.at("parallel_pending_area_mm2") },
                   { "unprocessed_area_mm2", proof.at("unprocessed_area_mm2") },
                   { "weighted_demand_mm2", proof.at("weighted_demand_mm2") },
                   { "retained_is_final", complete } } } };
  return out;
}
}
}
