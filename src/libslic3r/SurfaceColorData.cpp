#include "SurfaceColorData.hpp"

#include "TriangleMesh.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Slic3r {

struct SurfaceColorCompiledRgbaNodeSpan
{
    size_t subtree_node_count = 0;
    size_t subtree_color_count = 0;
};

struct SurfaceColorSourceResolverImpl
{
    SurfaceColorSourceResolverImpl(const SurfaceColorData &source_data,
                                   const indexed_triangle_set &source_mesh)
        : data(source_data), mesh(source_mesh)
    {
    }

    const SurfaceColorData &data;
    const indexed_triangle_set &mesh;
    SurfaceColorValidationStatus validation_status { SurfaceColorValidationStatus::InconsistentPayload };
    std::vector<SurfaceColorCompiledRgbaNodeSpan> rgba_node_spans;
};

namespace {

constexpr float kBarycentricTolerance = 1e-4f;
constexpr int   kMaxFacetTreeDepth     = 32;

bool checked_product(size_t lhs, size_t rhs, size_t &result)
{
    if (lhs != 0 && rhs > std::numeric_limits<size_t>::max() / lhs)
        return false;
    result = lhs * rhs;
    return true;
}

bool valid_enum(RgbaRasterAlphaMode value)
{
    return value == RgbaRasterAlphaMode::Straight || value == RgbaRasterAlphaMode::Opaque;
}

bool valid_enum(SurfaceTextureAddressMode value)
{
    return value == SurfaceTextureAddressMode::Clamp || value == SurfaceTextureAddressMode::Repeat;
}

bool valid_enum(SurfaceTextureFilterMode value)
{
    return value == SurfaceTextureFilterMode::Nearest || value == SurfaceTextureFilterMode::Bilinear;
}

bool valid_enum(SurfaceUvOrigin value)
{
    return value == SurfaceUvOrigin::BottomLeft || value == SurfaceUvOrigin::TopLeft;
}

bool valid_enum(SurfaceColorSourceKind value)
{
    switch (value) {
    case SurfaceColorSourceKind::None:
    case SurfaceColorSourceKind::RgbaFacets:
    case SurfaceColorSourceKind::ImageTexture:
    case SurfaceColorSourceKind::VertexColors:
    case SurfaceColorSourceKind::RawAtlas:
        return true;
    }
    return false;
}

bool read_tree_code(const std::vector<bool> &bits, size_t end, size_t &bit_idx, unsigned &code)
{
    if (end > bits.size() || bit_idx > end || end - bit_idx < 4)
        return false;

    code = 0;
    for (unsigned bit = 0; bit < 4; ++bit)
        code |= unsigned(bits[bit_idx++]) << bit;
    return true;
}

bool valid_non_leaf_tree_code(unsigned split_sides, unsigned special_side)
{
    return special_side <= 2 && (split_sides != 3 || special_side == 0);
}

bool compile_facet_tree(const RgbaFacetsData &data,
                        size_t bit_end,
                        size_t color_end,
                        size_t &bit_idx,
                        size_t &color_idx,
                        int depth,
                        size_t &node_budget,
                        std::vector<SurfaceColorCompiledRgbaNodeSpan> *node_spans)
{
    if (depth > kMaxFacetTreeDepth || node_budget == 0 || bit_idx % 4 != 0)
        return false;
    --node_budget;

    const size_t node_bit_idx = bit_idx;
    const size_t node_color_idx = color_idx;
    unsigned code = 0;
    if (!read_tree_code(data.bitstream, bit_end, bit_idx, code))
        return false;

    const unsigned split_sides = code & 0x3u;
    const unsigned special_side = (code >> 2) & 0x3u;
    if (split_sides == 0) {
        if (special_side != 0 || color_idx >= color_end || color_idx >= data.colors_rgba.size())
            return false;
        ++color_idx;
    } else {
        if (!valid_non_leaf_tree_code(split_sides, special_side))
            return false;
        for (unsigned child = 0; child <= split_sides; ++child) {
            if (!compile_facet_tree(data, bit_end, color_end, bit_idx, color_idx,
                                    depth + 1, node_budget, node_spans))
                return false;
        }
    }

    if (node_spans != nullptr) {
        const size_t node_idx = node_bit_idx / 4;
        if (node_idx >= node_spans->size() || bit_idx < node_bit_idx || color_idx < node_color_idx)
            return false;
        (*node_spans)[node_idx] = {
            (bit_idx - node_bit_idx) / 4,
            color_idx - node_color_idx
        };
    }
    return true;
}

bool compile_rgba_facets(const RgbaFacetsData &data,
                         std::vector<SurfaceColorCompiledRgbaNodeSpan> *node_spans)
{
    if (data.triangles_to_split.empty() || data.bitstream.empty() ||
        data.colors_rgba.empty() || data.bitstream.size() % 4 != 0)
        return false;

    std::vector<SurfaceColorCompiledRgbaNodeSpan> compiled;
    if (node_spans != nullptr)
        compiled.resize(data.bitstream.size() / 4);

    int32_t previous_triangle = -1;
    for (size_t mapping_idx = 0; mapping_idx < data.triangles_to_split.size(); ++mapping_idx) {
        const SurfaceColorFacetMapping &mapping = data.triangles_to_split[mapping_idx];
        const size_t bit_end = mapping_idx + 1 < data.triangles_to_split.size() ?
            size_t(data.triangles_to_split[mapping_idx + 1].bitstream_start_idx) : data.bitstream.size();
        const size_t color_end = mapping_idx + 1 < data.triangles_to_split.size() ?
            size_t(data.triangles_to_split[mapping_idx + 1].color_start_idx) : data.colors_rgba.size();
        if (mapping.triangle_idx < 0 || mapping.triangle_idx <= previous_triangle ||
            mapping.bitstream_start_idx < 0 || mapping.color_start_idx < 0 ||
            (mapping_idx == 0 && (mapping.bitstream_start_idx != 0 || mapping.color_start_idx != 0)) ||
            size_t(mapping.bitstream_start_idx) >= bit_end || bit_end > data.bitstream.size() ||
            size_t(mapping.color_start_idx) >= color_end || color_end > data.colors_rgba.size() ||
            size_t(mapping.bitstream_start_idx) % 4 != 0 || bit_end % 4 != 0)
            return false;

        size_t bit_idx = size_t(mapping.bitstream_start_idx);
        size_t color_idx = size_t(mapping.color_start_idx);
        size_t node_budget = (bit_end - bit_idx) / 4;
        if (!compile_facet_tree(data, bit_end, color_end, bit_idx, color_idx, 0,
                                node_budget, node_spans != nullptr ? &compiled : nullptr) ||
            bit_idx != bit_end || color_idx != color_end)
            return false;
        previous_triangle = mapping.triangle_idx;
    }

    if (node_spans != nullptr)
        *node_spans = std::move(compiled);
    return true;
}

std::array<std::array<Vec3f, 3>, 4> split_triangle(const std::array<Vec3f, 3> &vertices,
                                                   unsigned split_sides,
                                                   unsigned special_side)
{
    std::array<std::array<Vec3f, 3>, 4> children{};
    const unsigned j = (special_side + 1) % 3;
    const unsigned k = (special_side + 2) % 3;
    const Vec3f &a = vertices[special_side];
    const Vec3f &b = vertices[j];
    const Vec3f &c = vertices[k];
    const Vec3f ab = 0.5f * (a + b);
    const Vec3f bc = 0.5f * (b + c);
    const Vec3f ca = 0.5f * (c + a);

    if (split_sides == 1) {
        children[0] = {a, b, bc};
        children[1] = {bc, c, a};
    } else if (split_sides == 2) {
        children[0] = {a, ab, ca};
        children[1] = {ab, b, ca};
        children[2] = {b, c, ca};
    } else {
        children[0] = {a, ab, ca};
        children[1] = {ab, b, bc};
        children[2] = {bc, c, ca};
        children[3] = {ab, bc, ca};
    }
    return children;
}

bool expand_facet_tree(const RgbaFacetsData &data,
                       size_t bit_end,
                       size_t color_end,
                       size_t &bit_idx,
                       size_t &color_idx,
                       const std::array<Vec3f, 3> &vertices,
                       int depth,
                       std::vector<RgbaFacetLeafTriangle> &output)
{
    if (depth > kMaxFacetTreeDepth)
        return false;

    unsigned code = 0;
    if (!read_tree_code(data.bitstream, bit_end, bit_idx, code))
        return false;

    const unsigned split_sides  = code & 0x3u;
    const unsigned special_side = (code >> 2) & 0x3u;
    if (split_sides == 0) {
        if (special_side != 0 || color_idx >= color_end || color_idx >= data.colors_rgba.size())
            return false;
        output.push_back({ vertices, data.colors_rgba[color_idx++] });
        return true;
    }
    if (!valid_non_leaf_tree_code(split_sides, special_side))
        return false;

    const auto children = split_triangle(vertices, split_sides, special_side);
    // The reference encoder serializes children in descending index order.
    for (int child = int(split_sides); child >= 0; --child) {
        if (!expand_facet_tree(data, bit_end, color_end, bit_idx, color_idx,
                               children[size_t(child)], depth + 1, output))
            return false;
    }
    return true;
}

struct PreviewColorSummary
{
    double premultiplied_red   = 0.0;
    double premultiplied_green = 0.0;
    double premultiplied_blue  = 0.0;
    double alpha               = 0.0;

    void add(const PreviewColorSummary &other, double area_weight)
    {
        premultiplied_red   += other.premultiplied_red * area_weight;
        premultiplied_green += other.premultiplied_green * area_weight;
        premultiplied_blue  += other.premultiplied_blue * area_weight;
        alpha               += other.alpha * area_weight;
    }
};

PreviewColorSummary preview_color_summary(uint32_t rgba)
{
    const double alpha = double(rgba & 0xffu) / 255.0;
    return {
        double((rgba >> 24) & 0xffu) / 255.0 * alpha,
        double((rgba >> 16) & 0xffu) / 255.0 * alpha,
        double((rgba >> 8) & 0xffu) / 255.0 * alpha,
        alpha
    };
}

double preview_child_area_weight(unsigned split_sides, size_t child)
{
    if (split_sides == 1)
        return 0.5;
    if (split_sides == 2)
        return child == 2 ? 0.5 : 0.25;
    return 0.25;
}

uint32_t pack_preview_color(const PreviewColorSummary &summary)
{
    const double alpha = std::clamp(summary.alpha, 0.0, 1.0);
    const auto to_byte = [](double value) {
        return uint32_t(std::lround(std::clamp(value, 0.0, 1.0) * 255.0));
    };

    double red = 0.0;
    double green = 0.0;
    double blue = 0.0;
    if (alpha > 0.0) {
        red   = summary.premultiplied_red / alpha;
        green = summary.premultiplied_green / alpha;
        blue  = summary.premultiplied_blue / alpha;
    }

    return (to_byte(red) << 24) |
           (to_byte(green) << 16) |
           (to_byte(blue) << 8) |
           to_byte(alpha);
}

bool expand_preview_facet_tree(const RgbaFacetsData &data,
                               size_t bit_end,
                               size_t color_end,
                               size_t &bit_idx,
                               size_t &color_idx,
                               const std::array<Vec3f, 3> *vertices,
                               uint32_t depth,
                               const RgbaFacetPreviewLodOptions &options,
                               size_t output_budget,
                               std::vector<RgbaFacetLeafTriangle> &output,
                               PreviewColorSummary &summary)
{
    if (depth > uint32_t(kMaxFacetTreeDepth))
        return false;

    unsigned code = 0;
    if (!read_tree_code(data.bitstream, bit_end, bit_idx, code))
        return false;

    const unsigned split_sides  = code & 0x3u;
    const unsigned special_side = (code >> 2) & 0x3u;
    if (split_sides == 0) {
        if (special_side != 0 || color_idx >= color_end || color_idx >= data.colors_rgba.size())
            return false;

        const uint32_t rgba = data.colors_rgba[color_idx++];
        summary = preview_color_summary(rgba);
        if (vertices != nullptr) {
            if (output_budget == 0)
                return false;
            output.push_back({ *vertices, rgba });
        }
        return true;
    }
    if (!valid_non_leaf_tree_code(split_sides, special_side))
        return false;

    const size_t child_count = size_t(split_sides) + 1;
    const bool expand_children = vertices != nullptr &&
                                 depth < options.max_subdivision_depth &&
                                 output_budget >= child_count;
    std::array<std::array<Vec3f, 3>, 4> children{};
    if (expand_children)
        children = split_triangle(*vertices, split_sides, special_side);

    PreviewColorSummary combined;
    size_t remaining_budget = output_budget;
    for (int child = int(split_sides); child >= 0; --child) {
        const size_t child_idx = size_t(child);
        const std::array<Vec3f, 3> *child_vertices = nullptr;
        size_t child_budget = 0;
        if (expand_children) {
            // Reserve one output for each child that remains after this one.
            child_budget = remaining_budget - child_idx;
            child_vertices = &children[child_idx];
        }

        const size_t output_before = output.size();
        PreviewColorSummary child_summary;
        if (!expand_preview_facet_tree(data, bit_end, color_end, bit_idx, color_idx,
                                       child_vertices, depth + 1, options, child_budget,
                                       output, child_summary))
            return false;
        combined.add(child_summary, preview_child_area_weight(split_sides, child_idx));

        if (expand_children) {
            const size_t used = output.size() - output_before;
            if (used == 0 || used > child_budget)
                return false;
            remaining_budget -= used;
        }
    }

    summary = combined;
    if (vertices != nullptr && !expand_children) {
        if (output_budget == 0)
            return false;
        output.push_back({ *vertices, pack_preview_color(summary) });
    }
    return true;
}

bool barycentric_coordinates(const std::array<Vec3f, 3> &vertices, const Vec3f &point, Vec3f &weights)
{
    if (!vertices[0].allFinite() || !vertices[1].allFinite() ||
        !vertices[2].allFinite() || !point.allFinite())
        return false;

    const Vec3d origin = vertices[0].cast<double>();
    const Vec3d v0 = vertices[1].cast<double>() - origin;
    const Vec3d v1 = vertices[2].cast<double>() - origin;
    const Vec3d v2 = point.cast<double>() - origin;
    const double edge01_squared = v0.squaredNorm();
    const double edge02_squared = v1.squaredNorm();
    const double edge12_squared =
        (vertices[2].cast<double>() - vertices[1].cast<double>()).squaredNorm();
    const double max_edge_squared =
        std::max({edge01_squared, edge02_squared, edge12_squared});
    const Vec3d normal = v0.cross(v1);
    const double denominator = normal.squaredNorm();
    const double area_tolerance =
        8.0 * double(std::numeric_limits<float>::epsilon()) *
        max_edge_squared;
    if (!std::isfinite(max_edge_squared) || max_edge_squared <= 0.0 ||
        !std::isfinite(denominator) ||
        denominator <= area_tolerance * area_tolerance)
        return false;

    Vec3d precise_weights;
    precise_weights.y() = v2.cross(v1).dot(normal) / denominator;
    precise_weights.z() = v0.cross(v2).dot(normal) / denominator;
    precise_weights.x() = 1.0 - precise_weights.y() - precise_weights.z();
    if (!precise_weights.allFinite() ||
        precise_weights.minCoeff() < -double(kBarycentricTolerance) ||
        precise_weights.maxCoeff() > 1.0 + double(kBarycentricTolerance))
        return false;

    weights = precise_weights.cast<float>();
    return weights.allFinite();
}

std::array<Vec3f, 3> triangle_vertices(const indexed_triangle_set &mesh, size_t triangle_idx)
{
    const auto &indices = mesh.indices[triangle_idx];
    return {mesh.vertices[size_t(indices[0])], mesh.vertices[size_t(indices[1])], mesh.vertices[size_t(indices[2])]};
}

bool valid_triangle_indices(const indexed_triangle_set &mesh, size_t triangle_idx)
{
    if (triangle_idx >= mesh.indices.size())
        return false;
    const auto &indices = mesh.indices[triangle_idx];
    return indices[0] >= 0 && indices[1] >= 0 && indices[2] >= 0 &&
           size_t(indices[0]) < mesh.vertices.size() &&
           size_t(indices[1]) < mesh.vertices.size() &&
           size_t(indices[2]) < mesh.vertices.size();
}

SurfaceColorSample unpack_rgba(uint32_t rgba)
{
    SurfaceColorSample result;
    result.status = SurfaceColorSampleStatus::Ok;
    result.rgb = Vec3f(float((rgba >> 24) & 0xffu),
                       float((rgba >> 16) & 0xffu),
                       float((rgba >> 8) & 0xffu)) / 255.f;
    result.alpha = float(rgba & 0xffu) / 255.f;
    return result;
}

enum class CompiledFacetSampleResult : uint8_t {
    Match,
    NoMatch,
    Invalid
};

CompiledFacetSampleResult sample_compiled_facet_tree(
    const RgbaFacetsData &data,
    const std::vector<SurfaceColorCompiledRgbaNodeSpan> &node_spans,
    size_t bit_end,
    size_t color_end,
    size_t bit_idx,
    size_t color_idx,
    const std::array<Vec3f, 3> &vertices,
    const Vec3f &point,
    int depth,
    SurfaceColorSample &sample,
    size_t *visited_nodes)
{
    if (depth > kMaxFacetTreeDepth || bit_idx % 4 != 0 || bit_idx >= bit_end ||
        color_idx > color_end)
        return CompiledFacetSampleResult::Invalid;

    const size_t node_idx = bit_idx / 4;
    if (node_idx >= node_spans.size())
        return CompiledFacetSampleResult::Invalid;
    const SurfaceColorCompiledRgbaNodeSpan &span = node_spans[node_idx];
    if (span.subtree_node_count == 0 || span.subtree_node_count > (bit_end - bit_idx) / 4 ||
        span.subtree_color_count > color_end - color_idx)
        return CompiledFacetSampleResult::Invalid;
    if (visited_nodes != nullptr)
        ++*visited_nodes;

    const size_t node_start_bit = bit_idx;
    const size_t node_start_color = color_idx;
    unsigned code = 0;
    if (!read_tree_code(data.bitstream, bit_end, bit_idx, code))
        return CompiledFacetSampleResult::Invalid;

    const unsigned split_sides = code & 0x3u;
    const unsigned special_side = (code >> 2) & 0x3u;
    if (split_sides == 0) {
        if (special_side != 0 || span.subtree_node_count != 1 ||
            span.subtree_color_count != 1 || color_idx >= color_end ||
            color_idx >= data.colors_rgba.size())
            return CompiledFacetSampleResult::Invalid;
        Vec3f weights;
        if (!barycentric_coordinates(vertices, point, weights))
            return CompiledFacetSampleResult::NoMatch;
        sample = unpack_rgba(data.colors_rgba[color_idx]);
        return CompiledFacetSampleResult::Match;
    }
    if (!valid_non_leaf_tree_code(split_sides, special_side))
        return CompiledFacetSampleResult::Invalid;

    const auto children = split_triangle(vertices, split_sides, special_side);
    size_t child_bit_idx = bit_idx;
    size_t child_color_idx = color_idx;
    // The stream and the historical full DFS both visit geometric children in
    // descending order. Test a child before descending so unrelated subtrees
    // are skipped using their compiled spans, while shared-edge ties retain the
    // first-match behavior of the old traversal.
    for (int child = int(split_sides); child >= 0; --child) {
        if (child_bit_idx % 4 != 0 || child_bit_idx >= bit_end)
            return CompiledFacetSampleResult::Invalid;
        const size_t child_node_idx = child_bit_idx / 4;
        if (child_node_idx >= node_spans.size())
            return CompiledFacetSampleResult::Invalid;
        const SurfaceColorCompiledRgbaNodeSpan &child_span = node_spans[child_node_idx];
        if (child_span.subtree_node_count == 0 ||
            child_span.subtree_node_count > (bit_end - child_bit_idx) / 4 ||
            child_span.subtree_color_count > color_end - child_color_idx)
            return CompiledFacetSampleResult::Invalid;

        Vec3f weights;
        if (barycentric_coordinates(children[size_t(child)], point, weights)) {
            const CompiledFacetSampleResult result = sample_compiled_facet_tree(
                data, node_spans, bit_end, color_end, child_bit_idx, child_color_idx,
                children[size_t(child)], point, depth + 1, sample, visited_nodes);
            if (result != CompiledFacetSampleResult::NoMatch)
                return result;
        }

        child_bit_idx += child_span.subtree_node_count * 4;
        child_color_idx += child_span.subtree_color_count;
    }

    if (child_bit_idx != node_start_bit + span.subtree_node_count * 4 ||
        child_color_idx != node_start_color + span.subtree_color_count)
        return CompiledFacetSampleResult::Invalid;
    return CompiledFacetSampleResult::NoMatch;
}

// The preview already knows the root triangle's weights. Work in that
// canonical triangle so narrow mesh faces and float midpoint rounding cannot
// change which painted child owns a point.
bool barycentric_child_coordinates(const std::array<Vec3d, 3> &vertices,
                                   const Vec3d &point, Vec3d &weights)
{
    const Vec3d ab = vertices[1] - vertices[0];
    const Vec3d ac = vertices[2] - vertices[0];
    const Vec3d ap = point - vertices[0];
    const Vec3d normal = ab.cross(ac);
    const double denominator = normal.squaredNorm();
    if (!std::isfinite(denominator) || denominator <= 0.0)
        return false;
    weights.y() = ap.cross(ac).dot(normal) / denominator;
    weights.z() = ab.cross(ap).dot(normal) / denominator;
    weights.x() = 1.0 - weights.y() - weights.z();
    return weights.allFinite() && weights.minCoeff() >= -1e-4 &&
           weights.maxCoeff() <= 1.0001;
}

std::array<std::array<Vec3d, 3>, 4> split_barycentric_triangle(
    const std::array<Vec3d, 3> &vertices, unsigned split_sides, unsigned special_side)
{
    std::array<std::array<Vec3d, 3>, 4> children{};
    const unsigned j = (special_side + 1) % 3;
    const unsigned k = (special_side + 2) % 3;
    const Vec3d &a = vertices[special_side];
    const Vec3d &b = vertices[j];
    const Vec3d &c = vertices[k];
    const Vec3d ab = 0.5 * (a + b);
    const Vec3d bc = 0.5 * (b + c);
    const Vec3d ca = 0.5 * (c + a);

    if (split_sides == 1) {
        children[0] = {a, b, bc};
        children[1] = {bc, c, a};
    } else if (split_sides == 2) {
        children[0] = {a, ab, ca};
        children[1] = {ab, b, ca};
        children[2] = {b, c, ca};
    } else {
        children[0] = {a, ab, ca};
        children[1] = {ab, b, bc};
        children[2] = {bc, c, ca};
        children[3] = {ab, bc, ca};
    }
    return children;
}

CompiledFacetSampleResult sample_compiled_facet_tree_barycentric(
    const RgbaFacetsData &data,
    const std::vector<SurfaceColorCompiledRgbaNodeSpan> &node_spans,
    size_t bit_end,
    size_t color_end,
    size_t bit_idx,
    size_t color_idx,
    const std::array<Vec3d, 3> &vertices,
    const Vec3d &point,
    int depth,
    SurfaceColorSample &sample,
    size_t *visited_nodes)
{
    if (depth > kMaxFacetTreeDepth || bit_idx % 4 != 0 || bit_idx >= bit_end ||
        color_idx > color_end)
        return CompiledFacetSampleResult::Invalid;

    const size_t node_idx = bit_idx / 4;
    if (node_idx >= node_spans.size())
        return CompiledFacetSampleResult::Invalid;
    const SurfaceColorCompiledRgbaNodeSpan &span = node_spans[node_idx];
    if (span.subtree_node_count == 0 || span.subtree_node_count > (bit_end - bit_idx) / 4 ||
        span.subtree_color_count > color_end - color_idx)
        return CompiledFacetSampleResult::Invalid;
    if (visited_nodes != nullptr)
        ++*visited_nodes;

    const size_t node_start_bit = bit_idx;
    const size_t node_start_color = color_idx;
    unsigned code = 0;
    if (!read_tree_code(data.bitstream, bit_end, bit_idx, code))
        return CompiledFacetSampleResult::Invalid;

    const unsigned split_sides = code & 0x3u;
    const unsigned special_side = (code >> 2) & 0x3u;
    if (split_sides == 0) {
        if (special_side != 0 || span.subtree_node_count != 1 ||
            span.subtree_color_count != 1 || color_idx >= color_end ||
            color_idx >= data.colors_rgba.size())
            return CompiledFacetSampleResult::Invalid;
        Vec3d weights;
        if (!barycentric_child_coordinates(vertices, point, weights))
            return CompiledFacetSampleResult::NoMatch;
        sample = unpack_rgba(data.colors_rgba[color_idx]);
        return CompiledFacetSampleResult::Match;
    }
    if (!valid_non_leaf_tree_code(split_sides, special_side))
        return CompiledFacetSampleResult::Invalid;

    const auto children = split_barycentric_triangle(vertices, split_sides, special_side);
    size_t child_bit_idx = bit_idx;
    size_t child_color_idx = color_idx;
    // The stream and the historical full DFS both visit geometric children in
    // descending order. Test a child before descending so unrelated subtrees
    // are skipped using their compiled spans, while shared-edge ties retain the
    // first-match behavior of the old traversal.
    for (int child = int(split_sides); child >= 0; --child) {
        if (child_bit_idx % 4 != 0 || child_bit_idx >= bit_end)
            return CompiledFacetSampleResult::Invalid;
        const size_t child_node_idx = child_bit_idx / 4;
        if (child_node_idx >= node_spans.size())
            return CompiledFacetSampleResult::Invalid;
        const SurfaceColorCompiledRgbaNodeSpan &child_span = node_spans[child_node_idx];
        if (child_span.subtree_node_count == 0 ||
            child_span.subtree_node_count > (bit_end - child_bit_idx) / 4 ||
            child_span.subtree_color_count > color_end - child_color_idx)
            return CompiledFacetSampleResult::Invalid;

        Vec3d weights;
        if (barycentric_child_coordinates(children[size_t(child)], point, weights)) {
            const CompiledFacetSampleResult result = sample_compiled_facet_tree_barycentric(
                data, node_spans, bit_end, color_end, child_bit_idx, child_color_idx,
                children[size_t(child)], point, depth + 1, sample, visited_nodes);
            if (result != CompiledFacetSampleResult::NoMatch)
                return result;
        }

        child_bit_idx += child_span.subtree_node_count * 4;
        child_color_idx += child_span.subtree_color_count;
    }

    if (child_bit_idx != node_start_bit + span.subtree_node_count * 4 ||
        child_color_idx != node_start_color + span.subtree_color_count)
        return CompiledFacetSampleResult::Invalid;
    return CompiledFacetSampleResult::NoMatch;
}

float address_coordinate(float value, SurfaceTextureAddressMode mode)
{
    if (mode == SurfaceTextureAddressMode::Repeat) {
        value -= std::floor(value);
        return value;
    }
    return std::clamp(value, 0.f, 1.f);
}

double address_coordinate(double value, SurfaceTextureAddressMode mode)
{
    if (mode == SurfaceTextureAddressMode::Repeat)
        return value - std::floor(value);
    return std::clamp(value, 0.0, 1.0);
}

uint32_t address_texel(int64_t value, uint32_t extent, SurfaceTextureAddressMode mode)
{
    const int64_t size = int64_t(extent);
    if (mode == SurfaceTextureAddressMode::Repeat) {
        value %= size;
        if (value < 0)
            value += size;
        return uint32_t(value);
    }
    return uint32_t(std::clamp<int64_t>(value, 0, size - 1));
}

template<class Scalar, int Options>
SurfaceColorSample raster_sample(const RgbaRaster &raster,
                                 const ImageTextureSamplingOptions &options,
                                 Eigen::Matrix<Scalar, 2, 1, Options> uv)
{
    uv.x() = address_coordinate(uv.x(), options.address_u);
    uv.y() = address_coordinate(uv.y(), options.address_v);

    const double normalized_y = options.uv_origin == SurfaceUvOrigin::BottomLeft ?
        1.0 - double(uv.y()) : double(uv.y());
    // Match normalized OpenGL texture coordinates: texel centers are at
    // (i + 0.5) / extent. Addressing is applied per tap so a bilinear Repeat
    // footprint crosses the last/first texel seam exactly as the GPU does.
    const double x = double(uv.x()) * double(raster.width) - 0.5;
    const double y = normalized_y * double(raster.height) - 0.5;

    auto texel = [&raster](uint32_t px, uint32_t py) {
        const size_t offset = (size_t(py) * size_t(raster.width) + size_t(px)) * 4;
        SurfaceColorSample result;
        result.status = SurfaceColorSampleStatus::Ok;
        result.rgb = Vec3f(float(raster.pixels_rgba[offset]),
                           float(raster.pixels_rgba[offset + 1]),
                           float(raster.pixels_rgba[offset + 2])) / 255.f;
        result.alpha = raster.alpha_mode == RgbaRasterAlphaMode::Opaque ?
            1.f : float(raster.pixels_rgba[offset + 3]) / 255.f;
        return result;
    };

    if (options.filter == SurfaceTextureFilterMode::Nearest) {
        const int64_t nearest_x = int64_t(std::floor(x + 0.5));
        const int64_t nearest_y = int64_t(std::floor(y + 0.5));
        return texel(address_texel(nearest_x, raster.width, options.address_u),
                     address_texel(nearest_y, raster.height, options.address_v));
    }

    const int64_t x0 = int64_t(std::floor(x));
    const int64_t y0 = int64_t(std::floor(y));
    const int64_t x1 = x0 + 1;
    const int64_t y1 = y0 + 1;
    const float tx = float(x - double(x0));
    const float ty = float(y - double(y0));

    const SurfaceColorSample c00 = texel(address_texel(x0, raster.width, options.address_u),
                                         address_texel(y0, raster.height, options.address_v));
    const SurfaceColorSample c10 = texel(address_texel(x1, raster.width, options.address_u),
                                         address_texel(y0, raster.height, options.address_v));
    const SurfaceColorSample c01 = texel(address_texel(x0, raster.width, options.address_u),
                                         address_texel(y1, raster.height, options.address_v));
    const SurfaceColorSample c11 = texel(address_texel(x1, raster.width, options.address_u),
                                         address_texel(y1, raster.height, options.address_v));

    SurfaceColorSample result;
    result.status = SurfaceColorSampleStatus::Ok;
    result.rgb = (1.f - ty) * ((1.f - tx) * c00.rgb + tx * c10.rgb) +
                 ty * ((1.f - tx) * c01.rgb + tx * c11.rgb);
    result.alpha = (1.f - ty) * ((1.f - tx) * c00.alpha + tx * c10.alpha) +
                   ty * ((1.f - tx) * c01.alpha + tx * c11.alpha);
    return result;
}

SurfaceColorSample status_sample(SurfaceColorSampleStatus status)
{
    SurfaceColorSample result;
    result.status = status;
    return result;
}

char rgba_facets_hex_digit(unsigned value)
{
    value &= 0x0fu;
    return value < 10u ? char('0' + value) : char('A' + value - 10u);
}

int rgba_facets_hex_value(char value)
{
    if (value >= '0' && value <= '9')
        return int(value - '0');
    if (value >= 'A' && value <= 'F')
        return 10 + int(value - 'A');
    if (value >= 'a' && value <= 'f')
        return 10 + int(value - 'a');
    return -1;
}

void rgba_facets_append_nibble(std::vector<bool> &bits, unsigned value)
{
    for (unsigned bit = 0; bit < 4; ++bit)
        bits.emplace_back((value & (1u << bit)) != 0u);
}

void rgba_facets_append_uint32(std::string &out, uint32_t value)
{
    for (int shift = 28; shift >= 0; shift -= 4)
        out.push_back(rgba_facets_hex_digit((value >> shift) & 0x0fu));
}

bool rgba_facets_decode_bytes(std::string_view hex, std::string &decoded)
{
    if (hex.size() % 2 != 0)
        return false;

    std::string candidate;
    candidate.reserve(hex.size() / 2);
    for (size_t offset = 0; offset < hex.size(); offset += 2) {
        const int high = rgba_facets_hex_value(hex[offset]);
        const int low  = rgba_facets_hex_value(hex[offset + 1]);
        if (high < 0 || low < 0)
            return false;
        candidate.push_back(char((high << 4) | low));
    }
    decoded = std::move(candidate);
    return true;
}

} // namespace

bool expand_rgba_facets_to_leaf_triangles(const RgbaFacetsData &data,
                                          const indexed_triangle_set &mesh,
                                          std::vector<RgbaFacetLeafTriangle> &output)
{
    if (!data.valid())
        return false;

    std::vector<RgbaFacetLeafTriangle> candidate;
    candidate.reserve(data.colors_rgba.size());
    for (size_t mapping_idx = 0; mapping_idx < data.triangles_to_split.size(); ++mapping_idx) {
        const SurfaceColorFacetMapping &mapping = data.triangles_to_split[mapping_idx];
        if (mapping.triangle_idx < 0 || !valid_triangle_indices(mesh, size_t(mapping.triangle_idx)))
            return false;

        const size_t bit_end = mapping_idx + 1 < data.triangles_to_split.size() ?
            size_t(data.triangles_to_split[mapping_idx + 1].bitstream_start_idx) : data.bitstream.size();
        const size_t color_end = mapping_idx + 1 < data.triangles_to_split.size() ?
            size_t(data.triangles_to_split[mapping_idx + 1].color_start_idx) : data.colors_rgba.size();
        size_t bit_idx = size_t(mapping.bitstream_start_idx);
        size_t color_idx = size_t(mapping.color_start_idx);
        if (!expand_facet_tree(data, bit_end, color_end, bit_idx, color_idx,
                               triangle_vertices(mesh, size_t(mapping.triangle_idx)), 0, candidate) ||
            bit_idx != bit_end || color_idx != color_end)
            return false;
    }

    output = std::move(candidate);
    return true;
}

bool expand_rgba_facets_to_preview_triangles(const RgbaFacetsData &data,
                                             const indexed_triangle_set &mesh,
                                             const RgbaFacetPreviewLodOptions &options,
                                             std::vector<RgbaFacetLeafTriangle> &output)
{
    if (data.triangles_to_split.empty() || data.bitstream.empty() || data.colors_rgba.empty() ||
        data.triangles_to_split.size() > options.max_output_triangles)
        return false;

    std::vector<RgbaFacetLeafTriangle> candidate;
    const size_t reserve_count = std::min(options.max_output_triangles, data.colors_rgba.size());
    if (reserve_count > candidate.max_size())
        return false;
    candidate.reserve(reserve_count);

    int32_t previous_triangle = -1;
    size_t remaining_budget = options.max_output_triangles;
    for (size_t mapping_idx = 0; mapping_idx < data.triangles_to_split.size(); ++mapping_idx) {
        const SurfaceColorFacetMapping &mapping = data.triangles_to_split[mapping_idx];
        const size_t bit_end = mapping_idx + 1 < data.triangles_to_split.size() ?
            size_t(data.triangles_to_split[mapping_idx + 1].bitstream_start_idx) : data.bitstream.size();
        const size_t color_end = mapping_idx + 1 < data.triangles_to_split.size() ?
            size_t(data.triangles_to_split[mapping_idx + 1].color_start_idx) : data.colors_rgba.size();
        if (mapping.triangle_idx < 0 || mapping.triangle_idx <= previous_triangle ||
            mapping.bitstream_start_idx < 0 || mapping.color_start_idx < 0 ||
            (mapping_idx == 0 && (mapping.bitstream_start_idx != 0 || mapping.color_start_idx != 0)) ||
            size_t(mapping.bitstream_start_idx) >= bit_end || bit_end > data.bitstream.size() ||
            size_t(mapping.color_start_idx) >= color_end || color_end > data.colors_rgba.size() ||
            !valid_triangle_indices(mesh, size_t(mapping.triangle_idx)))
            return false;

        const size_t roots_after = data.triangles_to_split.size() - mapping_idx - 1;
        if (remaining_budget <= roots_after)
            return false;
        const size_t root_budget = remaining_budget - roots_after;
        const size_t output_before = candidate.size();
        size_t bit_idx = size_t(mapping.bitstream_start_idx);
        size_t color_idx = size_t(mapping.color_start_idx);
        const std::array<Vec3f, 3> root_vertices = triangle_vertices(mesh, size_t(mapping.triangle_idx));
        PreviewColorSummary root_summary;
        if (!expand_preview_facet_tree(data, bit_end, color_end, bit_idx, color_idx,
                                       &root_vertices, 0, options, root_budget,
                                       candidate, root_summary) ||
            bit_idx != bit_end || color_idx != color_end)
            return false;

        const size_t used = candidate.size() - output_before;
        if (used == 0 || used > root_budget)
            return false;
        remaining_budget -= used;
        previous_triangle = mapping.triangle_idx;
    }

    if (candidate.size() > options.max_output_triangles)
        return false;
    output = std::move(candidate);
    return true;
}

bool RgbaFacetsData::empty() const
{
    return triangles_to_split.empty() && bitstream.empty() && colors_rgba.empty() && metadata_json.empty();
}

bool RgbaFacetsData::valid() const
{
    return compile_rgba_facets(*this, nullptr);
}

std::string encode_validated_rgba_facets_3mf_triangle(const RgbaFacetsData &data,
                                                       int32_t triangle_idx)
{
    if (triangle_idx < 0)
        return {};

    const auto mapping_it = std::lower_bound(data.triangles_to_split.begin(),
                                             data.triangles_to_split.end(),
                                             triangle_idx,
                                             [](const SurfaceColorFacetMapping &mapping, int32_t idx) {
                                                 return mapping.triangle_idx < idx;
                                             });
    if (mapping_it == data.triangles_to_split.end() || mapping_it->triangle_idx != triangle_idx)
        return {};

    const auto next_it = std::next(mapping_it);
    if (mapping_it->bitstream_start_idx < 0 || mapping_it->color_start_idx < 0 ||
        (next_it != data.triangles_to_split.end() &&
         (next_it->bitstream_start_idx < 0 || next_it->color_start_idx < 0)))
        return {};

    const size_t bit_begin = size_t(mapping_it->bitstream_start_idx);
    const size_t bit_end = next_it == data.triangles_to_split.end() ?
        data.bitstream.size() : size_t(next_it->bitstream_start_idx);
    const size_t color_begin = size_t(mapping_it->color_start_idx);
    const size_t color_end = next_it == data.triangles_to_split.end() ?
        data.colors_rgba.size() : size_t(next_it->color_start_idx);
    if (bit_begin >= bit_end || bit_end > data.bitstream.size() ||
        (bit_end - bit_begin) % 4 != 0 || color_begin >= color_end ||
        color_end > data.colors_rgba.size())
        return {};

    std::string encoded;
    if (mapping_it == data.triangles_to_split.begin() && !data.metadata_json.empty()) {
        encoded.push_back('~');
        for (const unsigned char byte : data.metadata_json) {
            encoded.push_back(rgba_facets_hex_digit(byte >> 4));
            encoded.push_back(rgba_facets_hex_digit(byte));
        }
        encoded.push_back('~');
    }

    // OrcaSlicer stores the node nibbles in reverse order.
    for (size_t nibble_end = bit_end; nibble_end > bit_begin; nibble_end -= 4) {
        const size_t nibble_begin = nibble_end - 4;
        unsigned value = 0;
        for (unsigned bit = 0; bit < 4; ++bit)
            value |= unsigned(data.bitstream[nibble_begin + bit]) << bit;
        encoded.push_back(rgba_facets_hex_digit(value));
    }
    encoded.push_back('|');
    for (size_t color_idx = color_begin; color_idx < color_end; ++color_idx)
        rgba_facets_append_uint32(encoded, data.colors_rgba[color_idx]);
    return encoded;
}

std::string encode_rgba_facets_3mf_triangle(const RgbaFacetsData &data, int32_t triangle_idx)
{
    return data.valid() ? encode_validated_rgba_facets_3mf_triangle(data, triangle_idx) : std::string{};
}

namespace {

bool append_decoded_rgba_facets_3mf_triangle(RgbaFacetsData &data,
                                              int32_t triangle_idx,
                                              std::string_view encoded)
{
    if (triangle_idx < 0 || encoded.empty() ||
        (!data.triangles_to_split.empty() && data.triangles_to_split.back().triangle_idx >= triangle_idx))
        return false;

    size_t payload_begin = 0;
    bool has_metadata = false;
    std::string metadata;
    if (encoded.front() == '~') {
        if (!data.triangles_to_split.empty())
            return false;
        const size_t metadata_end = encoded.find('~', 1);
        if (metadata_end == std::string_view::npos ||
            !rgba_facets_decode_bytes(encoded.substr(1, metadata_end - 1), metadata))
            return false;
        has_metadata = true;
        payload_begin = metadata_end + 1;
    }

    const size_t separator = encoded.find('|', payload_begin);
    if (separator == std::string_view::npos || separator == payload_begin ||
        encoded.find('|', separator + 1) != std::string_view::npos)
        return false;

    const size_t tree_nibbles = separator - payload_begin;
    const size_t color_digits = encoded.size() - separator - 1;
    if (color_digits < 8 || color_digits % 8 != 0)
        return false;

    const size_t max_serialized_index = size_t(std::numeric_limits<int32_t>::max());
    if (data.bitstream.size() > max_serialized_index ||
        tree_nibbles > (max_serialized_index - data.bitstream.size()) / 4 ||
        data.colors_rgba.size() > max_serialized_index ||
        color_digits / 8 > max_serialized_index - data.colors_rgba.size())
        return false;

    RgbaFacetsData facet;
    facet.triangles_to_split.push_back({0, 0, 0});
    for (size_t offset = separator; offset > payload_begin; --offset) {
        const int value = rgba_facets_hex_value(encoded[offset - 1]);
        if (value < 0)
            return false;
        rgba_facets_append_nibble(facet.bitstream, unsigned(value));
    }
    for (size_t offset = separator + 1; offset < encoded.size(); offset += 8) {
        uint32_t rgba = 0;
        for (size_t digit = 0; digit < 8; ++digit) {
            const int value = rgba_facets_hex_value(encoded[offset + digit]);
            if (value < 0)
                return false;
            rgba = (rgba << 4) | uint32_t(value);
        }
        facet.colors_rgba.push_back(rgba);
    }
    if (!facet.valid())
        return false;

    // Reserve every growing container before changing semantic state. Inserts
    // below then copy only trivial values and cannot leave a partial triangle.
    data.triangles_to_split.reserve(data.triangles_to_split.size() + 1);
    data.bitstream.reserve(data.bitstream.size() + facet.bitstream.size());
    data.colors_rgba.reserve(data.colors_rgba.size() + facet.colors_rgba.size());
    if (has_metadata)
        data.metadata_json = std::move(metadata);

    data.triangles_to_split.push_back({triangle_idx,
                                       int32_t(data.bitstream.size()),
                                       int32_t(data.colors_rgba.size())});
    data.bitstream.insert(data.bitstream.end(), facet.bitstream.begin(), facet.bitstream.end());
    data.colors_rgba.insert(data.colors_rgba.end(), facet.colors_rgba.begin(), facet.colors_rgba.end());
    return true;
}

} // namespace

bool decode_rgba_facets_3mf_triangle(RgbaFacetsData &data,
                                     int32_t triangle_idx,
                                     std::string_view encoded)
{
    if (data.triangles_to_split.empty()) {
        if (!data.bitstream.empty() || !data.colors_rgba.empty() || !data.metadata_json.empty())
            return false;
    } else if (!data.valid()) {
        return false;
    }
    return append_decoded_rgba_facets_3mf_triangle(data, triangle_idx, encoded);
}

bool decode_rgba_facets_3mf(const std::vector<RgbaFacets3mfTriangleView> &encoded_facets,
                            RgbaFacetsData &data)
{
    if (encoded_facets.empty())
        return false;

    RgbaFacetsData candidate;
    for (const RgbaFacets3mfTriangleView &facet : encoded_facets) {
        if (!append_decoded_rgba_facets_3mf_triangle(candidate, facet.triangle_idx, facet.encoded))
            return false;
    }
    if (!candidate.valid())
        return false;
    data = std::move(candidate);
    return true;
}
bool RgbaRaster::empty() const
{
    return width == 0 && height == 0 && alpha_mode == RgbaRasterAlphaMode::Straight && pixels_rgba.empty();
}

bool RgbaRaster::valid() const
{
    if (width == 0 || height == 0 || !valid_enum(alpha_mode))
        return false;
    size_t pixel_count = 0;
    size_t byte_count = 0;
    return checked_product(size_t(width), size_t(height), pixel_count) &&
           checked_product(pixel_count, size_t(4), byte_count) &&
           pixels_rgba.size() == byte_count;
}

bool SurfaceTriangleUv::finite() const
{
    return valid <= 1 && uv[0].allFinite() && uv[1].allFinite() && uv[2].allFinite();
}

bool ImageTextureData::empty() const
{
    return image.empty() && triangle_uvs.empty() && uv_map_generator_version == 0 &&
           sampling == ImageTextureSamplingOptions{};
}

bool ImageTextureData::valid() const
{
    if (!image.valid() || triangle_uvs.empty() || uv_map_generator_version < 0 ||
        !valid_enum(sampling.address_u) || !valid_enum(sampling.address_v) ||
        !valid_enum(sampling.filter) || !valid_enum(sampling.uv_origin))
        return false;

    bool has_valid_uv = false;
    for (const SurfaceTriangleUv &triangle_uv : triangle_uvs) {
        if (!triangle_uv.finite())
            return false;
        has_valid_uv |= triangle_uv.valid != 0;
    }
    return has_valid_uv;
}

bool RawAtlasInput::empty() const
{
    return width == 0 && height == 0 && channels == 0 && bytes.empty() && mask.empty() &&
           channel_semantics.empty() && top_surface_slots.empty() && top_surface_depths.empty() &&
           triangle_uvs.empty() && metadata_json.empty();
}

bool RawAtlasInput::valid() const
{
    if (width == 0 || height == 0 || channels == 0 || triangle_uvs.empty() ||
        channel_semantics.size() != channels || top_surface_slots.size() != top_surface_depths.size())
        return false;

    size_t pixel_count = 0;
    size_t byte_count = 0;
    if (!checked_product(size_t(width), size_t(height), pixel_count) ||
        !checked_product(pixel_count, size_t(channels), byte_count) || bytes.size() != byte_count ||
        (!mask.empty() && mask.size() != pixel_count))
        return false;

    for (float depth : top_surface_depths) {
        if (!std::isfinite(depth))
            return false;
    }
    for (const SurfaceTriangleUv &triangle_uv : triangle_uvs) {
        if (!triangle_uv.finite())
            return false;
    }
    return true;
}

const RgbaFacetsData* SurfaceColorData::rgba_facets() const
{
    return m_source_kind == SurfaceColorSourceKind::RgbaFacets ? &m_rgba_facets : nullptr;
}

const ImageTextureData* SurfaceColorData::image_texture() const
{
    return m_source_kind == SurfaceColorSourceKind::ImageTexture && m_image_texture ?
        m_image_texture.get() : nullptr;
}

std::shared_ptr<const ImageTextureData> SurfaceColorData::image_texture_shared() const
{
    return m_source_kind == SurfaceColorSourceKind::ImageTexture ? m_image_texture : nullptr;
}

const VertexColorData* SurfaceColorData::vertex_colors() const
{
    return m_source_kind == SurfaceColorSourceKind::VertexColors ? &m_vertex_colors : nullptr;
}

const RawAtlasInput* SurfaceColorData::raw_atlas() const
{
    return m_source_kind == SurfaceColorSourceKind::RawAtlas ? &m_raw_atlas : nullptr;
}

void SurfaceColorData::clear_payloads()
{
    m_rgba_facets = RgbaFacetsData{};
    m_image_texture.reset();
    m_vertex_colors = VertexColorData{};
    m_raw_atlas = RawAtlasInput{};
}

bool SurfaceColorData::replace_rgba_facets(RgbaFacetsData data, const indexed_triangle_set &mesh)
{
    if (!data.valid())
        return false;
    for (const SurfaceColorFacetMapping &mapping : data.triangles_to_split) {
        if (size_t(mapping.triangle_idx) >= mesh.indices.size())
            return false;
    }
    for (size_t triangle_idx = 0; triangle_idx < mesh.indices.size(); ++triangle_idx) {
        if (!valid_triangle_indices(mesh, triangle_idx))
            return false;
    }
    if (payload_consistent() && m_source_kind == SurfaceColorSourceKind::RgbaFacets && m_rgba_facets == data)
        return true;
    clear_payloads();
    m_rgba_facets = std::move(data);
    m_source_kind = SurfaceColorSourceKind::RgbaFacets;
    touch();
    return true;
}

bool SurfaceColorData::replace_image_texture(ImageTextureData data, const indexed_triangle_set &mesh)
{
    if (!data.valid() || data.triangle_uvs.size() != mesh.indices.size())
        return false;
    for (size_t triangle_idx = 0; triangle_idx < mesh.indices.size(); ++triangle_idx) {
        if (!valid_triangle_indices(mesh, triangle_idx))
            return false;
    }
    if (payload_consistent() && m_source_kind == SurfaceColorSourceKind::ImageTexture &&
        m_image_texture && *m_image_texture == data)
        return true;

    // Allocate before mutating this object so allocation failure preserves the
    // previous authoritative source. Once published, this payload is only
    // exposed through const access and is therefore safe to share in snapshots.
    auto replacement = std::make_shared<ImageTextureData>(std::move(data));
    clear_payloads();
    m_image_texture = std::move(replacement);
    m_source_kind = SurfaceColorSourceKind::ImageTexture;
    touch();
    return true;
}

bool SurfaceColorData::replace_vertex_colors(VertexColorData data, const indexed_triangle_set &mesh)
{
    if (!data.valid() || data.colors_rgba.size() != mesh.vertices.size())
        return false;
    for (size_t triangle_idx = 0; triangle_idx < mesh.indices.size(); ++triangle_idx) {
        if (!valid_triangle_indices(mesh, triangle_idx))
            return false;
    }
    if (payload_consistent() && m_source_kind == SurfaceColorSourceKind::VertexColors && m_vertex_colors == data)
        return true;
    clear_payloads();
    m_vertex_colors = std::move(data);
    m_source_kind = SurfaceColorSourceKind::VertexColors;
    touch();
    return true;
}

bool SurfaceColorData::replace_raw_atlas(RawAtlasInput data, const indexed_triangle_set &mesh)
{
    if (!data.valid() || data.triangle_uvs.size() != mesh.indices.size())
        return false;
    for (size_t triangle_idx = 0; triangle_idx < mesh.indices.size(); ++triangle_idx) {
        if (!valid_triangle_indices(mesh, triangle_idx))
            return false;
    }
    if (payload_consistent() && m_source_kind == SurfaceColorSourceKind::RawAtlas && m_raw_atlas == data)
        return true;
    clear_payloads();
    m_raw_atlas = std::move(data);
    m_source_kind = SurfaceColorSourceKind::RawAtlas;
    touch();
    return true;
}

void SurfaceColorData::clear()
{
    if (m_source_kind == SurfaceColorSourceKind::None && payload_consistent())
        return;
    clear_payloads();
    m_source_kind = SurfaceColorSourceKind::None;
    touch();
}

bool SurfaceColorData::payload_consistent() const
{
    if (!valid_enum(m_source_kind))
        return false;
    const bool rgba_empty = m_rgba_facets.empty();
    const bool image_empty = !m_image_texture;
    const bool vertex_empty = m_vertex_colors.empty();
    const bool raw_empty = m_raw_atlas.empty();

    switch (m_source_kind) {
    case SurfaceColorSourceKind::None:
        return rgba_empty && image_empty && vertex_empty && raw_empty;
    case SurfaceColorSourceKind::RgbaFacets:
        return m_rgba_facets.valid() && image_empty && vertex_empty && raw_empty;
    case SurfaceColorSourceKind::ImageTexture:
        return rgba_empty && m_image_texture && m_image_texture->valid() && vertex_empty && raw_empty;
    case SurfaceColorSourceKind::VertexColors:
        return rgba_empty && image_empty && m_vertex_colors.valid() && raw_empty;
    case SurfaceColorSourceKind::RawAtlas:
        return rgba_empty && image_empty && vertex_empty && m_raw_atlas.valid();
    }
    return false;
}

SurfaceColorValidationStatus SurfaceColorData::validate_for_mesh(const indexed_triangle_set &mesh) const
{
    if (m_source_kind == SurfaceColorSourceKind::None)
        return payload_consistent() ? SurfaceColorValidationStatus::NoActiveSource :
                                      SurfaceColorValidationStatus::InconsistentPayload;
    if (!payload_consistent())
        return SurfaceColorValidationStatus::InconsistentPayload;

    switch (m_source_kind) {
    case SurfaceColorSourceKind::RgbaFacets:
        for (const SurfaceColorFacetMapping &mapping : m_rgba_facets.triangles_to_split) {
            if (mapping.triangle_idx < 0 || size_t(mapping.triangle_idx) >= mesh.indices.size())
                return SurfaceColorValidationStatus::MeshMismatch;
        }
        break;
    case SurfaceColorSourceKind::ImageTexture:
        if (!m_image_texture || m_image_texture->triangle_uvs.size() != mesh.indices.size())
            return SurfaceColorValidationStatus::MeshMismatch;
        break;
    case SurfaceColorSourceKind::VertexColors:
        if (m_vertex_colors.colors_rgba.size() != mesh.vertices.size())
            return SurfaceColorValidationStatus::MeshMismatch;
        break;
    case SurfaceColorSourceKind::RawAtlas:
        if (m_raw_atlas.triangle_uvs.size() != mesh.indices.size())
            return SurfaceColorValidationStatus::MeshMismatch;
        break;
    case SurfaceColorSourceKind::None:
        break;
    }

    for (size_t triangle_idx = 0; triangle_idx < mesh.indices.size(); ++triangle_idx) {
        if (!valid_triangle_indices(mesh, triangle_idx))
            return SurfaceColorValidationStatus::InvalidPayload;
    }
    return SurfaceColorValidationStatus::Valid;
}

bool SurfaceColorData::equals(const SurfaceColorData &rhs) const
{
    const bool image_equal = m_image_texture == rhs.m_image_texture ||
        (m_image_texture && rhs.m_image_texture && *m_image_texture == *rhs.m_image_texture);
    return m_source_kind == rhs.m_source_kind &&
           m_rgba_facets == rhs.m_rgba_facets &&
           image_equal &&
           m_vertex_colors == rhs.m_vertex_colors &&
           m_raw_atlas == rhs.m_raw_atlas;
}

void SurfaceColorData::assign(const SurfaceColorData &rhs)
{
    if (!timestamp_matches(rhs)) {
        m_source_kind = rhs.m_source_kind;
        m_rgba_facets = rhs.m_rgba_facets;
        m_image_texture = rhs.m_image_texture;
        m_vertex_colors = rhs.m_vertex_colors;
        m_raw_atlas = rhs.m_raw_atlas;
        copy_timestamp(rhs);
    }
}

void SurfaceColorData::assign(SurfaceColorData &&rhs)
{
    if (!timestamp_matches(rhs)) {
        m_source_kind = rhs.m_source_kind;
        m_rgba_facets = std::move(rhs.m_rgba_facets);
        m_image_texture = std::move(rhs.m_image_texture);
        m_vertex_colors = std::move(rhs.m_vertex_colors);
        m_raw_atlas = std::move(rhs.m_raw_atlas);
        copy_timestamp(rhs);
    }
}

SurfaceColorSourceResolver::SurfaceColorSourceResolver(const SurfaceColorData &data,
                                                       const indexed_triangle_set &mesh)
{
    auto impl = std::make_shared<SurfaceColorSourceResolverImpl>(data, mesh);
    if (data.m_source_kind != SurfaceColorSourceKind::RgbaFacets) {
        impl->validation_status = data.validate_for_mesh(mesh);
    } else if (data.m_image_texture || !data.m_vertex_colors.empty() ||
               !data.m_raw_atlas.empty() ||
               !compile_rgba_facets(data.m_rgba_facets, &impl->rgba_node_spans)) {
        impl->validation_status = SurfaceColorValidationStatus::InconsistentPayload;
    } else {
        impl->validation_status = SurfaceColorValidationStatus::Valid;
        for (const SurfaceColorFacetMapping &mapping : data.m_rgba_facets.triangles_to_split) {
            if (mapping.triangle_idx < 0 || size_t(mapping.triangle_idx) >= mesh.indices.size()) {
                impl->validation_status = SurfaceColorValidationStatus::MeshMismatch;
                break;
            }
        }
        if (impl->validation_status == SurfaceColorValidationStatus::Valid) {
            for (size_t triangle_idx = 0; triangle_idx < mesh.indices.size(); ++triangle_idx) {
                if (!valid_triangle_indices(mesh, triangle_idx)) {
                    impl->validation_status = SurfaceColorValidationStatus::InvalidPayload;
                    break;
                }
            }
        }
    }
    m_impl = std::move(impl);
}

SurfaceColorValidationStatus SurfaceColorSourceResolver::validation_status() const noexcept
{
    return m_impl != nullptr ? m_impl->validation_status :
                               SurfaceColorValidationStatus::InconsistentPayload;
}

size_t SurfaceColorSourceResolver::compiled_rgba_node_count() const noexcept
{
    return m_impl != nullptr ? m_impl->rgba_node_spans.size() : 0;
}

SurfaceColorSample SurfaceColorSourceResolver::sample_rgb(size_t triangle_idx,
                                                          const Vec3f &mesh_local_point,
                                                          size_t *rgba_nodes_visited) const
{
    if (rgba_nodes_visited != nullptr)
        *rgba_nodes_visited = 0;
    if (m_impl == nullptr || m_impl->validation_status == SurfaceColorValidationStatus::NoActiveSource)
        return status_sample(SurfaceColorSampleStatus::NoActiveSource);
    if (m_impl->validation_status != SurfaceColorValidationStatus::Valid)
        return status_sample(SurfaceColorSampleStatus::InvalidSource);

    const SurfaceColorData &data = m_impl->data;
    const indexed_triangle_set &mesh = m_impl->mesh;
    if (!valid_triangle_indices(mesh, triangle_idx))
        return status_sample(SurfaceColorSampleStatus::TriangleOutOfRange);

    const std::array<Vec3f, 3> vertices = triangle_vertices(mesh, triangle_idx);
    Vec3f weights;
    if (!barycentric_coordinates(vertices, mesh_local_point, weights))
        return status_sample(SurfaceColorSampleStatus::InvalidSamplePoint);

    switch (data.source_kind()) {
    case SurfaceColorSourceKind::ImageTexture: {
        const ImageTextureData &texture = *data.image_texture();
        const SurfaceTriangleUv &triangle_uv = texture.triangle_uvs[triangle_idx];
        if (triangle_uv.valid == 0)
            return status_sample(SurfaceColorSampleStatus::NoColorAtPoint);
        const Vec2f uv = weights.x() * triangle_uv.uv[0] +
                         weights.y() * triangle_uv.uv[1] +
                         weights.z() * triangle_uv.uv[2];
        return raster_sample(texture.image, texture.sampling, uv);
    }
    case SurfaceColorSourceKind::VertexColors: {
        const VertexColorData &vertex_colors = *data.vertex_colors();
        const auto &indices = mesh.indices[triangle_idx];
        const SurfaceColorSample c0 = unpack_rgba(vertex_colors.colors_rgba[size_t(indices[0])]);
        const SurfaceColorSample c1 = unpack_rgba(vertex_colors.colors_rgba[size_t(indices[1])]);
        const SurfaceColorSample c2 = unpack_rgba(vertex_colors.colors_rgba[size_t(indices[2])]);
        SurfaceColorSample result;
        result.status = SurfaceColorSampleStatus::Ok;
        result.rgb = weights.x() * c0.rgb + weights.y() * c1.rgb + weights.z() * c2.rgb;
        result.alpha = weights.x() * c0.alpha + weights.y() * c1.alpha + weights.z() * c2.alpha;
        return result;
    }
    case SurfaceColorSourceKind::RgbaFacets: {
        const RgbaFacetsData &facets = *data.rgba_facets();
        if (triangle_idx > size_t(std::numeric_limits<int32_t>::max()))
            return status_sample(SurfaceColorSampleStatus::InvalidSource);
        const auto mapping_it = std::lower_bound(facets.triangles_to_split.begin(),
                                                 facets.triangles_to_split.end(),
                                                 int32_t(triangle_idx),
                                                 [](const SurfaceColorFacetMapping &mapping, int32_t idx) {
                                                     return mapping.triangle_idx < idx;
                                                 });
        if (mapping_it == facets.triangles_to_split.end() || mapping_it->triangle_idx != int32_t(triangle_idx))
            return status_sample(SurfaceColorSampleStatus::NoColorAtPoint);
        const size_t mapping_idx = size_t(mapping_it - facets.triangles_to_split.begin());
        const size_t bit_end = mapping_idx + 1 < facets.triangles_to_split.size() ?
            size_t(facets.triangles_to_split[mapping_idx + 1].bitstream_start_idx) : facets.bitstream.size();
        const size_t color_end = mapping_idx + 1 < facets.triangles_to_split.size() ?
            size_t(facets.triangles_to_split[mapping_idx + 1].color_start_idx) : facets.colors_rgba.size();
        SurfaceColorSample result = status_sample(SurfaceColorSampleStatus::NoColorAtPoint);
        const CompiledFacetSampleResult sampled = sample_compiled_facet_tree(
            facets, m_impl->rgba_node_spans, bit_end, color_end,
            size_t(mapping_it->bitstream_start_idx), size_t(mapping_it->color_start_idx),
            vertices, mesh_local_point, 0, result, rgba_nodes_visited);
        if (sampled == CompiledFacetSampleResult::Invalid)
            return status_sample(SurfaceColorSampleStatus::InvalidSource);
        if (sampled == CompiledFacetSampleResult::NoMatch)
            return status_sample(SurfaceColorSampleStatus::InvalidSamplePoint);
        return result;
    }
    case SurfaceColorSourceKind::RawAtlas:
        return status_sample(SurfaceColorSampleStatus::UnsupportedSource);
    case SurfaceColorSourceKind::None:
        return status_sample(SurfaceColorSampleStatus::NoActiveSource);
    }
    return status_sample(SurfaceColorSampleStatus::InvalidSource);
}

SurfaceColorSample SurfaceColorSourceResolver::sample_rgb_barycentric(
    size_t triangle_idx, const Vec3d &barycentric_weights, size_t *rgba_nodes_visited) const
{
    if (rgba_nodes_visited != nullptr)
        *rgba_nodes_visited = 0;
    if (m_impl == nullptr || m_impl->validation_status == SurfaceColorValidationStatus::NoActiveSource)
        return status_sample(SurfaceColorSampleStatus::NoActiveSource);
    if (m_impl->validation_status != SurfaceColorValidationStatus::Valid)
        return status_sample(SurfaceColorSampleStatus::InvalidSource);

    const SurfaceColorData &data = m_impl->data;
    const indexed_triangle_set &mesh = m_impl->mesh;
    if (!valid_triangle_indices(mesh, triangle_idx))
        return status_sample(SurfaceColorSampleStatus::TriangleOutOfRange);

    if (!barycentric_weights.allFinite() ||
        std::abs(barycentric_weights.sum() - 1.0) > 1e-8 ||
        barycentric_weights.minCoeff() < -1e-4 ||
        barycentric_weights.maxCoeff() > 1.0001)
        return status_sample(SurfaceColorSampleStatus::InvalidSamplePoint);
    Vec3d weights = barycentric_weights.cwiseMax(0.0).cwiseMin(1.0);
    weights /= weights.sum();

    const auto &triangle = mesh.indices[triangle_idx];
    const Vec3d a = mesh.vertices[size_t(triangle[0])].cast<double>();
    const Vec3d ab = mesh.vertices[size_t(triangle[1])].cast<double>() - a;
    const Vec3d ac = mesh.vertices[size_t(triangle[2])].cast<double>() - a;
    const double area_squared = ab.cross(ac).squaredNorm();
    if (!std::isfinite(area_squared) || area_squared <= 0.0)
        return status_sample(SurfaceColorSampleStatus::InvalidSamplePoint);

    switch (data.source_kind()) {
    case SurfaceColorSourceKind::ImageTexture: {
        const ImageTextureData &texture = *data.image_texture();
        const SurfaceTriangleUv &triangle_uv = texture.triangle_uvs[triangle_idx];
        if (triangle_uv.valid == 0)
            return status_sample(SurfaceColorSampleStatus::NoColorAtPoint);
        const Vec2d uv = weights.x() * triangle_uv.uv[0].cast<double>() +
                         weights.y() * triangle_uv.uv[1].cast<double>() +
                         weights.z() * triangle_uv.uv[2].cast<double>();
        return raster_sample(texture.image, texture.sampling, uv);
    }
    case SurfaceColorSourceKind::VertexColors: {
        const VertexColorData &vertex_colors = *data.vertex_colors();
        const auto &indices = mesh.indices[triangle_idx];
        const SurfaceColorSample c0 = unpack_rgba(vertex_colors.colors_rgba[size_t(indices[0])]);
        const SurfaceColorSample c1 = unpack_rgba(vertex_colors.colors_rgba[size_t(indices[1])]);
        const SurfaceColorSample c2 = unpack_rgba(vertex_colors.colors_rgba[size_t(indices[2])]);
        SurfaceColorSample result;
        result.status = SurfaceColorSampleStatus::Ok;
        result.rgb = (weights.x() * c0.rgb.cast<double>() +
                      weights.y() * c1.rgb.cast<double>() +
                      weights.z() * c2.rgb.cast<double>()).cast<float>();
        result.alpha = float(weights.x() * c0.alpha + weights.y() * c1.alpha + weights.z() * c2.alpha);
        return result;
    }
    case SurfaceColorSourceKind::RgbaFacets: {
        const RgbaFacetsData &facets = *data.rgba_facets();
        if (triangle_idx > size_t(std::numeric_limits<int32_t>::max()))
            return status_sample(SurfaceColorSampleStatus::InvalidSource);
        const auto mapping_it = std::lower_bound(facets.triangles_to_split.begin(),
                                                 facets.triangles_to_split.end(),
                                                 int32_t(triangle_idx),
                                                 [](const SurfaceColorFacetMapping &mapping, int32_t idx) {
                                                     return mapping.triangle_idx < idx;
                                                 });
        if (mapping_it == facets.triangles_to_split.end() || mapping_it->triangle_idx != int32_t(triangle_idx))
            return status_sample(SurfaceColorSampleStatus::NoColorAtPoint);
        const size_t mapping_idx = size_t(mapping_it - facets.triangles_to_split.begin());
        const size_t bit_end = mapping_idx + 1 < facets.triangles_to_split.size() ?
            size_t(facets.triangles_to_split[mapping_idx + 1].bitstream_start_idx) : facets.bitstream.size();
        const size_t color_end = mapping_idx + 1 < facets.triangles_to_split.size() ?
            size_t(facets.triangles_to_split[mapping_idx + 1].color_start_idx) : facets.colors_rgba.size();
        SurfaceColorSample result = status_sample(SurfaceColorSampleStatus::NoColorAtPoint);
        const std::array<Vec3d, 3> vertices { Vec3d::UnitX(), Vec3d::UnitY(), Vec3d::UnitZ() };
        const CompiledFacetSampleResult sampled = sample_compiled_facet_tree_barycentric(
            facets, m_impl->rgba_node_spans, bit_end, color_end,
            size_t(mapping_it->bitstream_start_idx), size_t(mapping_it->color_start_idx),
            vertices, weights, 0, result, rgba_nodes_visited);
        if (sampled == CompiledFacetSampleResult::Invalid)
            return status_sample(SurfaceColorSampleStatus::InvalidSource);
        if (sampled == CompiledFacetSampleResult::NoMatch)
            return status_sample(SurfaceColorSampleStatus::InvalidSamplePoint);
        return result;
    }
    case SurfaceColorSourceKind::RawAtlas:
        return status_sample(SurfaceColorSampleStatus::UnsupportedSource);
    case SurfaceColorSourceKind::None:
        return status_sample(SurfaceColorSampleStatus::NoActiveSource);
    }
    return status_sample(SurfaceColorSampleStatus::InvalidSource);
}

std::shared_ptr<const SurfaceColorSourceResolver> SurfaceColorSourceResolverCache::resolve(
    const SurfaceColorData &data,
    const indexed_triangle_set &mesh)
{
    const ObjectBase::Timestamp timestamp = data.timestamp();
    for (auto entry = m_entries.begin(); entry != m_entries.end(); ++entry) {
        if (entry->data != &data || entry->mesh != &mesh)
            continue;
        if (entry->timestamp == timestamp)
            return entry->resolver;
        m_entries.erase(entry);
        break;
    }

    auto resolver = std::make_shared<const SurfaceColorSourceResolver>(data, mesh);
    m_entries.push_back({ &data, &mesh, timestamp, resolver });
    return resolver;
}

} // namespace Slic3r
