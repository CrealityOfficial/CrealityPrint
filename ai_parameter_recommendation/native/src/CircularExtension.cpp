#include "parameter_recommendation/Geometry.hpp"
#include <Eigen/Eigenvalues>
#include <Eigen/QR>
#include <algorithm>

namespace Creality {
namespace ParameterRecommendation {
FilterResult
circular_extension_filter(const Mesh& mesh,
                          const Region& r,
                          const Json& cfg,
                          const Json& context,
                          const Interrupt& stop)
{
  FilterResult out;
  out.evidence = { { "is_circular_bilateral_extension", false } };
  if (r.faces.size() < size_t(cfg.value("circular_extension_min_faces", 6)))
    return out;
  Eigen::Matrix2d covariance = Eigen::Matrix2d::Zero();
  double total = 0, maxweight = 0;
  for (auto f : r.faces) {
    const double w = std::max(mesh.areas[f], 1e-12);
    const Vec2 lateral = mesh.normals[f].head<2>();
    covariance += w * lateral * lateral.transpose();
    total += w;
    maxweight = std::max(maxweight, w);
  }
  covariance /= total;
  Eigen::SelfAdjointEigenSolver<Eigen::Matrix2d> eigen(covariance);
  const double energy = eigen.eigenvalues().cwiseMax(0).sum();
  if (energy <= 1e-9 ||
      eigen.eigenvalues().maxCoeff() / energy <
        cfg.value("circular_extension_min_normal_axis_share", .85))
    return out;
  const Vec2 axis = eigen.eigenvectors().col(1), tube(-axis.y(), axis.x());
  const double side =
    std::sin(cfg.value("circular_extension_min_side_angle_deg", 3.) *
             3.141592653589793 / 180.);
  double positive = 0, negative = 0;
  Eigen::MatrixXd design(r.faces.size(), 3);
  Eigen::VectorXd target(r.faces.size());
  for (size_t i = 0; i < r.faces.size(); ++i) {
    stop.check();
    const auto f = r.faces[i];
    const double w = std::max(mesh.areas[f], 1e-12),
                 n = mesh.normals[f].head<2>().dot(axis),
                 x = mesh.centers[f].head<2>().dot(axis),
                 z = mesh.centers[f].z(), root = std::sqrt(w / maxweight);
    if (n >= side)
      positive += w;
    if (n <= -side)
      negative += w;
    design.row(i) << 2 * x * root, 2 * z * root, root;
    target[i] = (x * x + z * z) * root;
  }
  const double share =
    cfg.value("circular_extension_min_each_side_area_share", .08);
  if (std::min(positive, negative) / total < share)
    return out;
  const auto qr = design.colPivHouseholderQr();
  if (qr.rank() < 3)
    return out;
  const Eigen::Vector3d solution = qr.solve(target);
  const double radius2 =
    solution.x() * solution.x() + solution.y() * solution.y() + solution.z();
  if (radius2 <= 1e-9)
    return out;
  const double radius = std::sqrt(radius2);
  double error = 0, concave = 0;
  for (auto f : r.faces) {
    const Vec2 point(mesh.centers[f].head<2>().dot(axis), mesh.centers[f].z()),
      normal(mesh.normals[f].head<2>().dot(axis), mesh.normals[f].z()),
      toward = solution.head<2>() - point;
    const double w = std::max(mesh.areas[f], 1e-12);
    error += w * std::pow(toward.norm() - radius, 2);
    if (normal.norm() * toward.norm() > 1e-9 &&
        normal.dot(toward) / (normal.norm() * toward.norm()) >=
          cfg.value("circular_extension_min_concave_alignment", .5))
      concave += w;
  }
  const double rmse = std::sqrt(error / total) / radius;
  out.evidence.update({ { "radius_mm", radius },
                        { "circle_fit_relative_rmse", rmse },
                        { "concave_alignment_area_share", concave / total } });
  if (rmse > cfg.value("circular_extension_max_fit_relative_rmse", .08) ||
      concave / total <
        cfg.value("circular_extension_min_concave_area_share", .7))
    return out;
  double section_min = 1e300, section_max = -section_min,
         along_min = section_min, along_max = -section_min;
  for (auto f : r.faces) {
    for (int k = 0; k < 3; ++k) {
      const Vec2 p = mesh.vertices[mesh.faces[f][k]].head<2>();
      section_min = std::min(section_min, p.dot(axis));
      section_max = std::max(section_max, p.dot(axis));
      along_min = std::min(along_min, p.dot(tube));
      along_max = std::max(along_max, p.dot(tube));
    }
  }
  const double section_span = section_max - section_min,
               along_span = along_max - along_min;
  if (section_span <= 1e-6 || along_span <= 1e-6)
    return out;
  double lengths[4] = { 0, 0, 0, 0 };
  for (auto id : mesh.region_edges(r.faces, true, stop)) {
    const auto& edge = mesh.edges[id];
    if (edge.faces.size() != 2) continue;
    const Vec2 mid =
      (mesh.vertices[edge.a] + mesh.vertices[edge.b]).head<2>() * .5;
    double distances[4] = {
      std::abs(mid.dot(axis) - section_min) / section_span,
      std::abs(section_max - mid.dot(axis)) / section_span,
      std::abs(mid.dot(tube) - along_min) / along_span,
      std::abs(along_max - mid.dot(tube)) / along_span
    };
    const auto side_index =
      std::min_element(distances, distances + 4) - distances;
    lengths[side_index] +=
      (mesh.vertices[edge.a] - mesh.vertices[edge.b]).norm();
  }
  size_t sides = 0;
  double perimeter = 0;
  for (double length : lengths) {
    sides += length >=
             cfg.value("circular_extension_min_connection_edge_length_mm", .2);
    perimeter += length;
  }
  out.evidence.update(
    { { "surrounding_connection_side_count", sides },
      { "surrounding_connection_edge_length_mm", perimeter } });
  if (sides < size_t(cfg.value(
                "circular_extension_min_surrounding_connection_sides", 4)))
    return out;
  const double h = std::max(1e-6, context.value("layer_height_mm", .2)),
               first = std::sqrt(std::max(0., 2 * radius * h - h * h)),
               second = std::sqrt(std::max(0., 4 * radius * h - 4 * h * h)),
               reach = std::max(0., second - first);
  out.evidence.update({ { "is_circular_bilateral_extension", true },
                        { "single_layer_max_reach_mm", reach } });
  if (reach <= cfg.value("circular_extension_max_single_layer_reach_mm", 1.))
    out.safe_faces = r.faces;
  return out;
}
FilterResult
thin_supported_filter(const Mesh& mesh,
                      const Region& r,
                      const Json& cfg,
                      const Json& context,
                      LayerSections& sections,
                      const Interrupt& stop)
{
  FilterResult out;
  if (!cfg.value("thin_supported_filter_enabled", true) || !mesh.watertight ||
      !mesh.orientation_positive)
    return out;
  double lo = 1e300, hi = -lo;
  for (auto f : r.faces)
    for (int k = 0; k < 3; ++k) {
      lo = std::min(lo, mesh.vertices[mesh.faces[f][k]].z());
      hi = std::max(hi, mesh.vertices[mesh.faces[f][k]].z());
    }
  const double layer = context.value("layer_height_mm", .2), plane = lo - layer,
               width = cfg.value("thin_support_max_reach_mm", .2);
  if (hi - lo > layer + 1e-8 || plane <= mesh.lower.z() || width <= 0)
    return out;
  try {
    stop.check();
    sections.set_roi(r.faces,width+1.);
    const auto target = sections.projection(r.faces),
               support = sections.at(plane);
    if (target.empty() || support.empty())
      return out;
    const auto expanded = Clipper2Lib::InflatePaths(
      support,
      width,
      Clipper2Lib::JoinType::Round,
      Clipper2Lib::EndType::Polygon,
      2.,
      7,
      width * (1 - std::cos(3.141592653589793 / 32.)));
    const double missing =
      LayerSections::area(LayerSections::subtract(target, expanded));
    out.evidence = { { "method", "whole_projection_within_lower_slice_buffer" },
                     { "max_reach_mm", width },
                     { "lower_slice_z_mm", plane },
                     { "uncovered_projection_area_mm2", missing } };
    if (missing <= 1e-8)
      out.safe_faces = r.faces;
  } catch (const Interrupted&) {
    throw;
  } catch (const std::exception& e) {
    out.verified = false;
    out.evidence["reason"] = e.what();
  }
  return out;
}
}
}
