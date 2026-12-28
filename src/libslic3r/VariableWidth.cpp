#include "VariableWidth.hpp"
#include "ExPolygon.hpp"
#include "Clipper2ZUtils.hpp"

namespace Slic3r {

static ExtrusionMultiPath convert_thick_polyline(const ThickPolyline&           thick_polyline,
                                                ExtrusionRole                  role,
                                                const Flow&                    flow,
                                                const float                    tolerance,
                                                const float                    merge_tolerance,
                                                double                         overhang,
                                                const std::optional<uint32_t>& perimeter_index, bool preserve_single_edge)
{
    ExtrusionMultiPath multi_path;
    ExtrusionPath      path(role);
    ThickLines         lines = thick_polyline.thicklines();

    for (int i = 0; i < (int) lines.size(); ++i) {
        const ThickLine& line = lines[i];
        if (line.a_width < SCALED_EPSILON && line.b_width < SCALED_EPSILON) {
            continue;
        }

        assert(line.a_width >= SCALED_EPSILON && line.b_width >= SCALED_EPSILON);

        const coordf_t line_len = line.length();
        const bool short_wall_edge = preserve_single_edge && lines.size() == 1 &&
                                     line_len > 0. && line_len < SCALED_EPSILON;
        if (line_len < SCALED_EPSILON && !short_wall_edge) {
            // The line is so tiny that we don't care about its width when we connect it to another line.
            if (!path.empty())
                path.polyline.points.back() = line.b; // If the variable path is non-empty, connect this tiny line to it.
            else if (i + 1 < (int) lines.size())      // If there is at least one following line, connect this tiny line to it.
                lines[i + 1].a = line.a;
            else if (!multi_path.paths.empty())
                multi_path.paths.back().polyline.points.back() = line.b; // Connect this tiny line to the last finished path.

            // If any of the above isn't satisfied, then remove this tiny line.
            continue;
        }

        double thickness_delta = fabs(line.a_width - line.b_width);
        if (thickness_delta > tolerance && !short_wall_edge) {
            const auto            segments = (unsigned int) ceil(thickness_delta / tolerance);
            const coordf_t        seg_len  = line_len / segments;
            Points                pp;
            std::vector<coordf_t> width;
            {
                pp.push_back(line.a);
                width.push_back(line.a_width);
                for (size_t j = 1; j < segments; ++j) {
                    pp.push_back((line.a.cast<double>() + (line.b - line.a).cast<double>().normalized() * (j * seg_len)).cast<coord_t>());

                    coordf_t w = line.a_width + (j * seg_len) * (line.b_width - line.a_width) / line_len;
                    width.push_back(w);
                    width.push_back(w);
                }
                pp.push_back(line.b);
                width.push_back(line.b_width);

                assert(pp.size() == segments + 1u);
                assert(width.size() == segments * 2);
            }

            // delete this line and insert new ones
            lines.erase(lines.begin() + i);
            for (size_t j = 0; j < segments; ++j) {
                ThickLine new_line(pp[j], pp[j + 1]);
                new_line.a_width = width[2 * j];
                new_line.b_width = width[2 * j + 1];
                lines.insert(lines.begin() + i + j, new_line);
            }

            --i;
            continue;
        }

        const double w = fmax(line.a_width, line.b_width);

        const Flow new_flow = (role == erOverhangPerimeter && flow.bridge()) ?
                                  flow :
                                  flow.with_width(unscale<float>(w) + flow.height() * float(1. - 0.25 * PI));
        if (path.polyline.points.empty()) {
            path.polyline.append(line.a);
            path.polyline.append(line.b);
// Convert from spacing to extrusion width based on the extrusion model
// of a square extrusion ended with semi circles.
#ifdef SLIC3R_DEBUG
            printf("  filling %f gap\n", flow.width);
#endif
            path.mm3_per_mm = new_flow.mm3_per_mm();
            path.width      = new_flow.width();
            path.height     = new_flow.height();
            if (perimeter_index.has_value())
                path.perimeter_index = static_cast<uint16_t>(
                    *perimeter_index); // Prusa VFA, The external perimeter has value 0, the first internal perimeter has 1, and so on.

        } else {
            assert(path.width >= EPSILON);
            thickness_delta = scaled<double>(fabs(path.width - new_flow.width()));
            if (thickness_delta <= merge_tolerance) {
                // the width difference between this line and the current flow
                // (of the previous line) width is within the accepted tolerance
                path.polyline.append(line.b);
            } else {
                // we need to initialize a new line
                multi_path.paths.emplace_back(std::move(path));
                path = ExtrusionPath(role);
                --i;
            }
        }
    }
    if (path.polyline.is_valid()) {
        path.overhang_degree = overhang;
        multi_path.paths.emplace_back(std::move(path));
    }
    return multi_path;
}

// BBS: new function to filter width to avoid too fragmented segments
ExtrusionMultiPath thick_polyline_to_multi_path(const ThickPolyline &line, ExtrusionRole role, const Flow &flow,
                                                float tolerance, float merge_tolerance, double overhang,
                                                const std::optional<uint32_t> &perimeter_index)
{
    return convert_thick_polyline(line, role, flow, tolerance, merge_tolerance, overhang, perimeter_index, false);
}

ExtrusionMultiPath closed_wall_fragment_to_path(const ThickPolyline &fragment, ExtrusionRole role,
                                               const Flow &flow, uint32_t perimeter_index, double overhang)
{
    return convert_thick_polyline(fragment, role, flow, scaled<float>(0.05), float(SCALED_EPSILON),
                                  overhang, perimeter_index, true);
}

static ExtrusionPaths thick_polyline_to_extrusion_paths_2(const ThickPolyline&           thick_polyline,
                                                          ExtrusionRole                  role,
                                                          const Flow&                    flow,
                                                          const float                    tolerance,
                                                          const std::optional<uint32_t>& perimeter_index,
                                                          bool average_end_widths = false)
{
    ExtrusionPaths paths;
    ExtrusionPath  path(role);
    ThickLines     lines = thick_polyline.thicklines();

    size_t start_index = 0;
    double max_width, min_width;

    for (int i = 0; i < (int) lines.size(); ++i) {
        const ThickLine& line = lines[i];

        if (i == 0) {
            max_width = line.a_width;
            min_width = line.a_width;
        }

        const coordf_t line_len = line.length();
        if (line_len < SCALED_EPSILON)
            continue;

        double thickness_delta = std::max(fabs(max_width - line.b_width), fabs(min_width - line.b_width));
        // BBS: has large difference in width
        if (thickness_delta > tolerance) {
            // BBS: 1 generate path from start_index to i(not included)
            if (start_index != i) {
                path          = ExtrusionPath(role);
                double length = lines[start_index].length();
                double sum    = lines[start_index].length() * 0.5 * (lines[start_index].a_width + lines[start_index].b_width);
                path.polyline.append(lines[start_index].a);
                for (int idx = start_index + 1; idx < i; idx++) {
                    length += lines[idx].length();
                    sum += lines[idx].length() * 0.5 * (lines[idx].a_width + lines[idx].b_width);
                    path.polyline.append(lines[idx].a);
                }
                path.polyline.append(lines[i].a);
                if (length > SCALED_EPSILON) {
                    double w        = sum / length;
                    Flow   new_flow = flow.with_width(unscale<float>(w) + flow.height() * float(1. - 0.25 * PI));
                    path.mm3_per_mm = new_flow.mm3_per_mm();
                    path.width      = new_flow.width();
                    path.height     = new_flow.height();
                    if (perimeter_index.has_value())
                        path.perimeter_index = static_cast<uint16_t>(
                            *perimeter_index); // Prusa VFA, The external perimeter has value 0, the first internal perimeter has 1, and so on.
                    paths.emplace_back(std::move(path));
                }
            }

            start_index = i;
            max_width   = line.a_width;
            min_width   = line.a_width;

            // BBS: 2 handle the i-th segment
            thickness_delta = fabs(line.a_width - line.b_width);
            if (thickness_delta > tolerance) {
                const unsigned int    segments = (unsigned int) ceil(thickness_delta / tolerance);
                const coordf_t        seg_len  = line_len / segments;
                Points                pp;
                std::vector<coordf_t> width;
                {
                    pp.push_back(line.a);
                    width.push_back(line.a_width);
                    for (size_t j = 1; j < segments; ++j) {
                        pp.push_back(
                            (line.a.cast<double>() + (line.b - line.a).cast<double>().normalized() * (j * seg_len)).cast<coord_t>());

                        coordf_t w = line.a_width + (j * seg_len) * (line.b_width - line.a_width) / line_len;
                        width.push_back(w);
                        width.push_back(w);
                    }
                    pp.push_back(line.b);
                    width.push_back(line.b_width);

                    assert(pp.size() == segments + 1u);
                    assert(width.size() == segments * 2);
                }

                // delete this line and insert new ones
                lines.erase(lines.begin() + i);
                for (size_t j = 0; j < segments; ++j) {
                    ThickLine new_line(pp[j], pp[j + 1]);
                    new_line.a_width = width[2 * j];
                    new_line.b_width = width[2 * j + 1];
                    lines.insert(lines.begin() + i + j, new_line);
                }
                --i;
                continue;
            }
        }
        // BBS: just update the max and min width and continue
        else {
            max_width = std::max(max_width, std::max(line.a_width, line.b_width));
            min_width = std::min(min_width, std::min(line.a_width, line.b_width));
        }
    }
    // BBS: handle the remaining segment
    size_t final_size = lines.size();
    if (start_index < final_size) {
        path          = ExtrusionPath(role);
        double length = lines[start_index].length();
        const auto segment_width = [average_end_widths](const ThickLine &line) {
            return average_end_widths ? 0.5 * (line.a_width + line.b_width) : double(line.a_width);
        };
        double sum    = length * segment_width(lines[start_index]);
        path.polyline.append(lines[start_index].a);
        for (int idx = start_index + 1; idx < final_size; idx++) {
            length += lines[idx].length();
            sum += lines[idx].length() * segment_width(lines[idx]);
            path.polyline.append(lines[idx].a);
        }
        path.polyline.append(lines[final_size - 1].b);
        if (length > SCALED_EPSILON) {
            double w        = sum / length;
            Flow   new_flow = flow.with_width(unscale<float>(w) + flow.height() * float(1. - 0.25 * PI));
            path.mm3_per_mm = new_flow.mm3_per_mm();
            path.width      = new_flow.width();
            path.height     = new_flow.height();
            if (perimeter_index.has_value())
                path.perimeter_index = static_cast<uint16_t>(
                    *perimeter_index); // Prusa VFA, The external perimeter has value 0, the first internal perimeter has 1, and so on.
            paths.emplace_back(std::move(path));
        }
    }

    return paths;
}

static void append_variable_width_paths(ExtrusionPaths &&paths, std::vector<ExtrusionEntity *> &out)
{
    if (paths.empty())
        return;
    if (paths.front().first_point() == paths.back().last_point())
        out.emplace_back(new ExtrusionLoop(std::move(paths)));
    else
        for (ExtrusionPath &path : paths)
            out.emplace_back(new ExtrusionPath(std::move(path)));
}

ExtrusionPaths monotonic_gap_paths(const ThickPolyline &line, const Flow &flow)
{
    return thick_polyline_to_extrusion_paths_2(line, erGapFill, flow, float(scale_(0.05)), std::nullopt, true);
}

void variable_width(const ThickPolylines&          polylines,
                    ExtrusionRole                  role,
                    const Flow&                    flow,
                    const std::optional<uint32_t>& perimeter_index,
                    std::vector<ExtrusionEntity*>& out)
{
    // This value determines granularity of adaptive width, as G-code does not allow
    // variable extrusion within a single move; this value shall only affect the amount
    // of segments, and any pruning shall be performed before we apply this tolerance.
    const float tolerance = float(scale_(0.05));
    for (const ThickPolyline& p : polylines) {
        ExtrusionPaths paths = thick_polyline_to_extrusion_paths_2(p, role, flow, tolerance, perimeter_index);
        append_variable_width_paths(std::move(paths), out);
    }
}

// The labels on open edges recover the source path, width and direction after clipping.
void variable_width_clipped(const ThickPolylines &polylines, ExtrusionRole role, const Flow &flow,
                            const Polygons &clip, double min_length, std::vector<ExtrusionEntity *> &out)
{
    using Clipper2Lib_Z::Clipper64;
    using Clipper2Lib_Z::ClipType;
    using Clipper2Lib_Z::FillRule;
    using Clipper2Lib_Z::Path64;
    using Clipper2Lib_Z::Paths64;
    using Clipper2Lib_Z::Point64;
    struct SourceEdge {
        size_t curve, path;
        Line line;
    };
    std::vector<ExtrusionPaths> curves;
    std::vector<SourceEdge> edges;
    std::vector<size_t> curve_edge_offsets{0};
    Paths64 subjects;
    for (const ThickPolyline &polyline : polylines) {
        if (polyline.length() < min_length)
            continue;
        ExtrusionPaths paths = thick_polyline_to_extrusion_paths_2(polyline, role, flow, float(scale_(0.05)), std::nullopt);
        for (size_t i = 0; i < paths.size(); ++i) {
            const Points &points = paths[i].polyline.points;
            for (size_t j = 1; j < points.size(); ++j) {
                const Point &a = points[j - 1], &b = points[j];
                if (a == b)
                    continue;
                edges.push_back({curves.size(), i, Line(a, b)});
                int64_t id = int64_t(edges.size());
                subjects.push_back({Point64(a.x(), a.y(), id), Point64(b.x(), b.y(), id)});
            }
        }
        curves.push_back(std::move(paths));
        curve_edge_offsets.push_back(edges.size());
    }
    if (subjects.empty())
        return;

    Clipper64 clipper;
    clipper.AddOpenSubject(subjects);
    Paths64 mask;
    for (const Polygon &polygon : clip)
        mask.push_back(Clipper2ZUtils::to_zpath64(polygon.points, 0));
    clipper.AddClip(mask);
    // Clipper2 passes the subject edge first when it intersects a clip edge.
    clipper.SetZCallback([](const Point64 &a, const Point64 &, const Point64 &, const Point64 &, Point64 &point) { point.z = a.z; });
    Paths64 closed, open;
    clipper.Execute(ClipType::Intersection, FillRule::NonZero, closed, open);

    struct Piece {
        size_t edge;
        double position;
        Point a, b;
    };
    std::vector<Piece> pieces;
    for (const Path64 &piece : open) {
        if (piece.size() < 2 || piece.front() == piece.back())
            continue;
        if (piece.front().z <= 0 || size_t(piece.front().z) > edges.size())
            throw LogicError("Missing source edge on clipped variable-width extrusion");
        const size_t edge = size_t(piece.front().z - 1);
        const Line &line = edges[edge].line;
        Point a(piece.front().x, piece.front().y), b(piece.back().x, piece.back().y);
        const Vec2d direction = line.b.cast<double>() - line.a.cast<double>();
        if ((b.cast<double>() - a.cast<double>()).dot(direction) < 0.)
            std::swap(a, b);
        pieces.push_back({edge, (a.cast<double>() - line.a.cast<double>()).dot(direction), a, b});
    }
    std::sort(pieces.begin(), pieces.end(), [](const Piece &a, const Piece &b) {
        return std::tie(a.edge, a.position) < std::tie(b.edge, b.position);
    });

    auto piece = pieces.begin();
    for (size_t c = 0; c < curves.size(); ++c) {
        std::vector<ExtrusionPaths> runs;
        const auto first_piece = piece;
        size_t previous_path = size_t(-1), previous_edge = size_t(-1);
        for (; piece != pieces.end() && edges[piece->edge].curve == c; ++piece) {
            const SourceEdge &source = edges[piece->edge];
            const size_t path = source.path;
            const bool connected = !runs.empty() && runs.back().back().last_point() == piece->a &&
                (piece->edge == previous_edge || (piece->edge == previous_edge + 1 &&
                 piece->a == source.line.a && piece->a == edges[previous_edge].line.b));
            if (!connected) {
                runs.emplace_back();
                previous_path = size_t(-1);
            }
            if (path == previous_path)
                runs.back().back().polyline.append(piece->b);
            else
                runs.back().emplace_back(Polyline(piece->a, piece->b), curves[c][path]);
            previous_path = path;
            previous_edge = piece->edge;
        }
        // Join only the portions on both original edges incident to a closed line's seam.
        if (runs.size() > 1 && first_piece->edge == curve_edge_offsets[c] && previous_edge + 1 == curve_edge_offsets[c + 1] &&
            curves[c].front().first_point() == curves[c].back().last_point() &&
            first_piece->a == curves[c].front().first_point() && runs.back().back().last_point() == first_piece->a) {
            if (curves[c].size() == 1)
                runs.back().back().polyline.append(std::move(runs.front().front().polyline));
            else
                append(runs.back(), std::move(runs.front()));
            runs.front() = std::move(runs.back());
            runs.pop_back();
        }
        for (ExtrusionPaths &run : runs) {
            double length = 0.;
            for (const ExtrusionPath &path : run)
                length += path.length();
            if (length >= min_length)
                append_variable_width_paths(std::move(run), out);
        }
    }
}

} // namespace Slic3r
