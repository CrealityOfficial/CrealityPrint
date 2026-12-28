#include "TextureMappingTargetColor.hpp"

#include "Color.hpp"
#include "AABBMesh.hpp"
#include "AABBTreeIndirect.hpp"
#include "ImageProjectionRawAtlas.hpp"
#include "MixedFilament.hpp"
#include "ModelObject.hpp"
#include "ModelInstance.hpp"
#include "ModelVolume.hpp"
#include "TriangleMesh.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <iomanip>
#include <sstream>
#include <mutex>
#include <atomic>
#include <unordered_map>

namespace Slic3r {

const TextureMappingZone *texture_mapping_object_zone(
    const ModelObject &object, const TextureMappingManager &manager) noexcept
{
    if (const std::optional<uint64_t> stable_id =
            texture_mapping_object_binding_stable_id(object.config))
        return manager.zone_from_stable_id(*stable_id);

    // Read old projects that stored the binding in wall_filament. New edits
    // never write this representation.
    const ConfigOption *legacy = object.config.option("wall_filament");
    return legacy != nullptr && legacy->getInt() > 0 ?
        manager.zone_from_runtime_id(
            static_cast<unsigned int>(legacy->getInt())) : nullptr;
}

bool has_texture_mapping_projection(const ModelObject &object) noexcept
{
    return std::any_of(object.volumes.begin(), object.volumes.end(),
        [](const ModelVolume *volume) {
            if (volume == nullptr || !volume->is_model_part())
                return false;
            switch (volume->surface_color_data.source_kind()) {
            case SurfaceColorSourceKind::ImageTexture:
            case SurfaceColorSourceKind::RawAtlas:
            case SurfaceColorSourceKind::RgbaFacets:
                return true;
            default:
                return false;
            }
        });
}

const TextureMappingZone *active_texture_mapping_object_zone(
    const ModelObject &object, const TextureMappingManager &manager) noexcept
{
    return has_texture_mapping_projection(object) ?
        texture_mapping_object_zone(object, manager) : nullptr;
}

int inactive_legacy_texture_mapping_wall(
    const ModelObject &object, const TextureMappingManager &manager) noexcept
{
    if (texture_mapping_object_binding_stable_id(object.config) ||
        has_texture_mapping_projection(object))
        return 0;
    const TextureMappingZone *zone = texture_mapping_object_zone(object, manager);
    return zone != nullptr && zone->zone_id_1based ? int(*zone->zone_id_1based) : 0;
}

unsigned int resolve_texture_mapping_base_runtime_id(
    const ModelObject &object, const ModelVolume &volume, unsigned int default_runtime_id)
{
    unsigned int selected = default_runtime_id;
    const bool independent_binding =
        texture_mapping_object_binding_stable_id(object.config).has_value();
    auto apply = [&selected, independent_binding](const ConfigBase &config) {
        const auto apply_key = [&selected, &config](const char *key) {
            if (const ConfigOption *option = config.option(key)) {
                const int value = option->getInt();
                if (value < 0) return false;
                if (value > 0) selected = unsigned(value);
            }
            return true;
        };
        if (!apply_key("extruder"))
            return false;
        return !independent_binding || apply_key("wall_filament");
    };
    if (!apply(object.config.get()) || !apply(volume.config.get()))
        return 0;
    if (!volume.material_id().empty()) {
        const ModelMaterial *material = volume.material();
        if (material == nullptr || !apply(material->config.get()))
            return 0;
    }
    return selected;
}
std::optional<SolverColorRGB> resolve_texture_mapping_target_color(
    unsigned int runtime_id, const MixedFilamentManager &mixed,
    const std::vector<std::string> &physical_colors)
{
    if (runtime_id == 0)
        return std::nullopt;
    const std::string *encoded = nullptr;
    if (runtime_id <= physical_colors.size()) {
        encoded = &physical_colors[runtime_id - 1];
    } else if (const MixedFilament *entry =
                   mixed.mixed_filament_from_id(runtime_id, physical_colors.size());
               entry != nullptr && entry->is_available(physical_colors.size())) {
        encoded = &entry->display_color;
    }
    ColorRGB color;
    if (encoded == nullptr || !decode_color(*encoded, color))
        return std::nullopt;
    return SolverColorRGB {{ color.r(), color.g(), color.b() }};
}

namespace {

uint32_t packed_rgb(const SolverColorRGB &rgb)
{
    auto byte = [](float value) { return uint32_t(std::lround(std::clamp(value, 0.f, 1.f) * 255.f)); };
    return (byte(rgb[0]) << 24) | (byte(rgb[1]) << 16) | (byte(rgb[2]) << 8) | 255u;
}

// MMU's variable-length leaf states and RGBA's palette leaves share the same
// descending-child split topology. Decode with explicit stream/depth limits,
// replacing only the leaf payload; never deserialize unchecked input into a
// mutable TriangleSelector.
bool build_painted_targets(const ModelVolume &volume, const MixedFilamentManager &mixed,
                           const std::vector<std::string> &colors, const SolverColorRGB &base,
                           RgbaFacetsData &output, std::vector<bool> &none_leaves)
{
    const auto &input = volume.mmu_segmentation_facets.get_data();
    if (input.triangles_to_split.empty())
        return input.bitstream.empty();
    constexpr size_t max_nodes = 4'000'000;
    size_t budget = max_nodes;
    int previous_triangle = -1;
    auto append_code = [&output](unsigned code) {
        for (unsigned bit = 0; bit < 4; ++bit)
            output.bitstream.push_back((code & (1u << bit)) != 0);
    };
    for (size_t index = 0; index < input.triangles_to_split.size(); ++index) {
        const auto &mapping = input.triangles_to_split[index];
        const size_t end = index + 1 < input.triangles_to_split.size() ?
            size_t(input.triangles_to_split[index + 1].bitstream_start_idx) : input.bitstream.size();
        if (mapping.triangle_idx <= previous_triangle || mapping.triangle_idx < 0 ||
            size_t(mapping.triangle_idx) >= volume.mesh().its.indices.size() ||
            mapping.bitstream_start_idx < 0 || size_t(mapping.bitstream_start_idx) >= end ||
            end > input.bitstream.size() || (mapping.bitstream_start_idx % 4) != 0 ||
            (index == 0 && mapping.bitstream_start_idx != 0))
            return false;
        previous_triangle = mapping.triangle_idx;
        size_t cursor = size_t(mapping.bitstream_start_idx);
        auto read = [&](unsigned &code) {
            if (cursor > end || end - cursor < 4)
                return false;
            code = 0;
            for (unsigned bit = 0; bit < 4; ++bit)
                code |= unsigned(input.bitstream[cursor++]) << bit;
            return true;
        };
        output.triangles_to_split.push_back({ mapping.triangle_idx,
            int32_t(output.bitstream.size()), int32_t(output.colors_rgba.size()) });
        std::function<bool(unsigned)> decode = [&](unsigned depth) {
            if (depth > 64 || budget == 0)
                return false;
            --budget;
            unsigned code = 0;
            if (!read(code))
                return false;
            const unsigned splits = code & 3u;
            if (splits != 0) {
                const unsigned side = code >> 2;
                if (side > 2 || (splits == 3 && side != 0))
                    return false;
                append_code(code);
                for (unsigned child = 0; child <= splits; ++child)
                    if (!decode(depth + 1))
                        return false;
                return true;
            }
            unsigned state = code >> 2;
            if (state == 3) {
                unsigned extension = 0;
                state = 3;
                do {
                    if (!read(extension) || state > unsigned(kMaxTextureMappingRuntimeChannels))
                        return false;
                    state += extension;
                } while (extension == 15);
            }
            const auto rgb = state == 0 ? std::optional<SolverColorRGB>(base) :
                resolve_texture_mapping_target_color(state, mixed, colors);
            if (!rgb)
                return false;
            append_code(0);
            output.colors_rgba.push_back(packed_rgb(*rgb));
            none_leaves.push_back(state == 0);
            return true;
        };
        if (!decode(0) || cursor != end)
            return false;
    }
    return output.valid();
}

// Filter coverage and premultiplied color together. Straight-alpha filtering
// followed by multiplication would darken colored pixels next to transparent
// atlas padding, and cannot be fixed by changing the fallback color.
SurfaceColorSample sample_image_coverage_uv(const ImageTextureData &texture, const Vec2d &uv)
{
    SurfaceColorSample result;
    auto coordinate = [](double value, SurfaceTextureAddressMode mode) {
        return mode == SurfaceTextureAddressMode::Repeat ? value - std::floor(value) : std::clamp(value, 0.0, 1.0);
    };
    const double u = coordinate(uv.x(), texture.sampling.address_u);
    const double v = coordinate(uv.y(), texture.sampling.address_v);
    const double x = u * texture.image.width - 0.5;
    const double y = (texture.sampling.uv_origin == SurfaceUvOrigin::BottomLeft ? 1.0 - v : v) * texture.image.height - 0.5;
    auto address = [](int64_t value, uint32_t extent, SurfaceTextureAddressMode mode) {
        if (mode == SurfaceTextureAddressMode::Repeat) {
            value %= int64_t(extent);
            if (value < 0) value += extent;
            return uint32_t(value);
        }
        return uint32_t(std::clamp<int64_t>(value, 0, int64_t(extent) - 1));
    };
    auto tap = [&](int64_t px, int64_t py) {
        const size_t offset = (size_t(address(py, texture.image.height, texture.sampling.address_v)) * texture.image.width +
                              address(px, texture.image.width, texture.sampling.address_u)) * 4;
        const auto &bytes = texture.image.pixels_rgba;
        const float alpha = float(bytes[offset + 3]) / 255.f;
        return Vec4f(float(bytes[offset]) / 255.f * alpha, float(bytes[offset + 1]) / 255.f * alpha,
                     float(bytes[offset + 2]) / 255.f * alpha, alpha);
    };
    Vec4f filtered;
    if (texture.sampling.filter == SurfaceTextureFilterMode::Nearest) {
        filtered = tap(int64_t(std::floor(x + 0.5)), int64_t(std::floor(y + 0.5)));
    } else {
        const int64_t x0 = int64_t(std::floor(x)), y0 = int64_t(std::floor(y));
        const float tx = float(x - double(x0)), ty = float(y - double(y0));
        filtered = (1.f - ty) * ((1.f - tx) * tap(x0, y0) + tx * tap(x0 + 1, y0)) +
                   ty * ((1.f - tx) * tap(x0, y0 + 1) + tx * tap(x0 + 1, y0 + 1));
    }
    result.status = SurfaceColorSampleStatus::Ok;
    result.alpha = std::clamp(filtered.w(), 0.f, 1.f);
    result.rgb = Vec3f::Zero();
    if (result.alpha > 0.f)
        result.rgb = (filtered.head<3>() / result.alpha).cwiseMax(0.f).cwiseMin(1.f);
    return result;
}
SurfaceColorSample sample_image_coverage(const ImageTextureData &texture,
                                         const indexed_triangle_set &mesh,
                                         size_t triangle, const Vec3f &point)
{
    SurfaceColorSample result;
    result.status = SurfaceColorSampleStatus::InvalidSamplePoint;
    if (triangle >= mesh.indices.size() || triangle >= texture.triangle_uvs.size() || !point.allFinite())
        return result;
    const auto &mapping = texture.triangle_uvs[triangle];
    if (!mapping.valid) {
        result.status = SurfaceColorSampleStatus::NoColorAtPoint;
        return result;
    }
    const auto &indices = mesh.indices[triangle];
    const Vec3d a = mesh.vertices[size_t(indices[0])].cast<double>();
    const Vec3d ab = mesh.vertices[size_t(indices[1])].cast<double>() - a;
    const Vec3d ac = mesh.vertices[size_t(indices[2])].cast<double>() - a;
    const Vec3d ap = point.cast<double>() - a;
    const Vec3d normal = ab.cross(ac);
    const double denominator = normal.squaredNorm();
    if (!std::isfinite(denominator) || denominator <= 1e-24)
        return result;
    const double b = ap.cross(ac).dot(normal) / denominator;
    const double c = ab.cross(ap).dot(normal) / denominator;
    const Vec3d weights(1.0 - b - c, b, c);
    if (!weights.allFinite() || weights.minCoeff() < -1e-4 || weights.maxCoeff() > 1.0001)
        return result;
    const Vec2d uv = weights.x() * mapping.uv[0].cast<double>() +
        weights.y() * mapping.uv[1].cast<double>() + weights.z() * mapping.uv[2].cast<double>();
    return sample_image_coverage_uv(texture, uv);
}
bool normalize_barycentric_weights(const Vec3d &input, Vec3d &weights)
{
    if (!input.allFinite() || std::abs(input.sum() - 1.0) > 1e-8 ||
        input.minCoeff() < -1e-4 || input.maxCoeff() > 1.0001)
        return false;
    weights = input.cwiseMax(0.0).cwiseMin(1.0);
    weights /= weights.sum();
    return true;
}
TextureMappingRgbSampleResult source_failure(SurfaceColorSampleStatus status)
{
    switch (status) {
    case SurfaceColorSampleStatus::TriangleOutOfRange:
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::TriangleOutOfRange);
    case SurfaceColorSampleStatus::InvalidSamplePoint:
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
    case SurfaceColorSampleStatus::UnsupportedSource:
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::UnsupportedSource);
    default:
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
    }
}

} // namespace

struct TextureMappingTargetColorResolver::Impl
{
    bool ready { false };
    std::optional<SolverColorRGB> base;
    std::shared_ptr<const TriangleMesh> mesh;
    SurfaceColorData source_data;
    SurfaceColorData paint_data;
    RgbaFacetsData legacy_painted_targets;
    std::unique_ptr<SurfaceColorSourceResolver> surface;
    std::unique_ptr<SurfaceColorSourceResolver> paint;

    TextureMappingRgbSampleResult underlay(size_t triangle, const Vec3f &point,
                                         const SolverColorRGB *region_base = nullptr) const
    {
        if (!ready || !base || !mesh)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
        if (region_base != nullptr && !std::all_of(region_base->begin(), region_base->end(),
                [](float value) { return std::isfinite(value) && value >= 0.f && value <= 1.f; }))
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::NonFiniteColor);
        if (!point.allFinite())
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
        if (triangle >= mesh->its.indices.size())
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::TriangleOutOfRange);
        const auto &indices = mesh->its.indices[triangle];
        const Vec3d a = mesh->its.vertices[size_t(indices[0])].cast<double>();
        const Vec3d ab = mesh->its.vertices[size_t(indices[1])].cast<double>() - a;
        const Vec3d ac = mesh->its.vertices[size_t(indices[2])].cast<double>() - a;
        const Vec3d ap = point.cast<double>() - a;
        const Vec3d normal = ab.cross(ac);
        const double denominator = normal.squaredNorm();
        if (!std::isfinite(denominator) || denominator <= 1e-24)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
        const double b = ap.cross(ac).dot(normal) / denominator;
        const double c = ab.cross(ap).dot(normal) / denominator;
        if (!std::isfinite(b) || !std::isfinite(c) || std::min({1.0 - b - c, b, c}) < -1e-4 ||
            std::max({1.0 - b - c, b, c}) > 1.0001)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
        if (paint) {
            const auto color = paint->sample_rgb(triangle, point);
            if (color.has_color()) {
                if (color.alpha > 0.f)
                    return TextureMappingRgbSampleResult::hit({{ color.rgb.x(), color.rgb.y(), color.rgb.z() }});
            } else if (color.status != SurfaceColorSampleStatus::NoColorAtPoint)
                return source_failure(color.status);
        }
        return TextureMappingRgbSampleResult::hit(region_base != nullptr ? *region_base : *base);
    }

    TextureMappingRgbSampleResult sample(size_t triangle, const Vec3f &point,
                                         const SolverColorRGB *region_base = nullptr) const
    {
        const auto background = underlay(triangle, point, region_base);
        if (background.outcome != TextureMappingSampleOutcome::Hit)
            return background;
        if (const RawAtlasInput *raw = source_data.raw_atlas()) {
            const auto result = sample_projected_raw_atlas(*raw, mesh->its, triangle, point);
            return result.outcome == TextureMappingSampleOutcome::Miss ? background : result;
        }
        if (!surface)
            return background;
        const ImageTextureData *image = source_data.image_texture();
        const SurfaceColorSample color = image != nullptr && image->image.alpha_mode == RgbaRasterAlphaMode::Straight ?
            sample_image_coverage(*image, mesh->its, triangle, point) : surface->sample_rgb(triangle, point);
        if (color.status == SurfaceColorSampleStatus::NoColorAtPoint)
            return background;
        if (!color.has_color())
            return source_failure(color.status);
        if (!color.rgb.allFinite() || !std::isfinite(color.alpha) || color.alpha < 0.f || color.alpha > 1.f ||
            color.rgb.minCoeff() < 0.f || color.rgb.maxCoeff() > 1.f)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::NonFiniteColor);
        SolverColorRGB result;
        for (size_t channel = 0; channel < result.size(); ++channel)
            result[channel] = color.rgb[int(channel)] * color.alpha + background.rgb[channel] * (1.f - color.alpha);
        return TextureMappingRgbSampleResult::hit(result);
    }
    TextureMappingRgbSampleResult underlay_barycentric(size_t triangle, const Vec3d &input,
                                         const SolverColorRGB *region_base = nullptr) const
    {
        if (!ready || !base || !mesh)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
        if (region_base != nullptr && !std::all_of(region_base->begin(), region_base->end(),
                [](float value) { return std::isfinite(value) && value >= 0.f && value <= 1.f; }))
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::NonFiniteColor);
        if (triangle >= mesh->its.indices.size())
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::TriangleOutOfRange);
        Vec3d weights;
        if (!normalize_barycentric_weights(input, weights))
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
        const auto &indices = mesh->its.indices[triangle];
        const Vec3d a = mesh->its.vertices[size_t(indices[0])].cast<double>();
        const Vec3d ab = mesh->its.vertices[size_t(indices[1])].cast<double>() - a;
        const Vec3d ac = mesh->its.vertices[size_t(indices[2])].cast<double>() - a;
        const double area_squared = ab.cross(ac).squaredNorm();
        if (!std::isfinite(area_squared) || area_squared <= 0.0)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
        if (paint) {
            const auto color = paint->sample_rgb_barycentric(triangle, weights);
            if (color.has_color()) {
                if (color.alpha > 0.f)
                    return TextureMappingRgbSampleResult::hit({{ color.rgb.x(), color.rgb.y(), color.rgb.z() }});
            } else if (color.status != SurfaceColorSampleStatus::NoColorAtPoint)
                return source_failure(color.status);
        }
        return TextureMappingRgbSampleResult::hit(region_base != nullptr ? *region_base : *base);
    }

    TextureMappingRgbSampleResult sample_barycentric(size_t triangle, const Vec3d &input,
                                         const SolverColorRGB *region_base = nullptr) const
    {
        const auto background = underlay_barycentric(triangle, input, region_base);
        if (background.outcome != TextureMappingSampleOutcome::Hit)
            return background;
        Vec3d weights;
        normalize_barycentric_weights(input, weights);
        if (const RawAtlasInput *raw = source_data.raw_atlas()) {
            const auto result = sample_projected_raw_atlas_barycentric(*raw, mesh->its, triangle, weights);
            return result.outcome == TextureMappingSampleOutcome::Miss ? background : result;
        }
        if (!surface)
            return background;
        SurfaceColorSample color;
        const ImageTextureData *image = source_data.image_texture();
        if (image != nullptr && image->image.alpha_mode == RgbaRasterAlphaMode::Straight) {
            const auto &mapping = image->triangle_uvs[triangle];
            if (!mapping.valid)
                return background;
            const Vec2d uv = weights.x() * mapping.uv[0].cast<double>() +
                weights.y() * mapping.uv[1].cast<double>() + weights.z() * mapping.uv[2].cast<double>();
            color = sample_image_coverage_uv(*image, uv);
        } else {
            color = surface->sample_rgb_barycentric(triangle, weights);
        }
        if (color.status == SurfaceColorSampleStatus::NoColorAtPoint)
            return background;
        if (!color.has_color())
            return source_failure(color.status);
        if (!color.rgb.allFinite() || !std::isfinite(color.alpha) || color.alpha < 0.f || color.alpha > 1.f ||
            color.rgb.minCoeff() < 0.f || color.rgb.maxCoeff() > 1.f)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::NonFiniteColor);
        SolverColorRGB result;
        for (size_t channel = 0; channel < result.size(); ++channel)
            result[channel] = color.rgb[int(channel)] * color.alpha + background.rgb[channel] * (1.f - color.alpha);
        return TextureMappingRgbSampleResult::hit(result);
    }

    TextureMappingRgbSampleResult sample_spatial_barycentric(size_t triangle, const Vec3d &input,
        const TextureMappingRegionBaseSnapshot &regional, const double *slice_z,
        TextureMappingRegionBaseQueryCursor *cursor = nullptr) const
    {
        if (!ready || !base || !mesh || !regional.valid())
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
        if (slice_z != nullptr && !std::isfinite(*slice_z))
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
        if (triangle >= mesh->its.indices.size())
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::TriangleOutOfRange);
        Vec3d weights;
        if (!normalize_barycentric_weights(input, weights))
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
        const auto &indices = mesh->its.indices[triangle];
        const Vec3d a = mesh->its.vertices[size_t(indices[0])].cast<double>();
        const Vec3d b = mesh->its.vertices[size_t(indices[1])].cast<double>();
        const Vec3d c = mesh->its.vertices[size_t(indices[2])].cast<double>();
        const double area_squared = (b - a).cross(c - a).squaredNorm();
        if (!std::isfinite(area_squared) || area_squared <= 0.0)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
        // Match the preview raster's original double point exactly. Normalized
        // weights are used for source/paint sampling, not for moving a region boundary.
        const Vec3d point = input.x() * a + input.y() * b + input.z() * c;
        if (!point.allFinite())
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
        const auto underlay = [&]() {
            const auto region = slice_z != nullptr ?
                (cursor != nullptr ? regional.sample_at_print_z(point, *slice_z, *cursor) : regional.sample_at_print_z(point, *slice_z)) :
                (cursor != nullptr ? regional.sample(point, *cursor) : regional.sample(point));
            return region.outcome == TextureMappingSampleOutcome::Hit ?
                underlay_barycentric(triangle, input, &region.rgb) : region;
        };
        if (const RawAtlasInput *raw = source_data.raw_atlas()) {
            const auto result = sample_projected_raw_atlas_barycentric(*raw, mesh->its, triangle, weights);
            return result.outcome == TextureMappingSampleOutcome::Miss ? underlay() : result;
        }
        if (!surface)
            return underlay();
        SurfaceColorSample color;
        const ImageTextureData *image = source_data.image_texture();
        if (image != nullptr && image->image.alpha_mode == RgbaRasterAlphaMode::Straight) {
            const auto &mapping = image->triangle_uvs[triangle];
            if (!mapping.valid)
                return underlay();
            const Vec2d uv = weights.x() * mapping.uv[0].cast<double>() +
                weights.y() * mapping.uv[1].cast<double>() + weights.z() * mapping.uv[2].cast<double>();
            color = sample_image_coverage_uv(*image, uv);
        } else {
            color = surface->sample_rgb_barycentric(triangle, weights);
        }
        if (color.status == SurfaceColorSampleStatus::NoColorAtPoint)
            return underlay();
        if (!color.has_color())
            return source_failure(color.status);
        if (!color.rgb.allFinite() || !std::isfinite(color.alpha) || color.alpha < 0.f || color.alpha > 1.f ||
            color.rgb.minCoeff() < 0.f || color.rgb.maxCoeff() > 1.f)
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::NonFiniteColor);
        if (color.alpha == 1.f)
            return TextureMappingRgbSampleResult::hit({{color.rgb.x(), color.rgb.y(), color.rgb.z()}});
        const auto background = underlay();
        if (background.outcome != TextureMappingSampleOutcome::Hit)
            return background;
        SolverColorRGB result;
        for (size_t channel = 0; channel < result.size(); ++channel)
            result[channel] = color.rgb[int(channel)] * color.alpha + background.rgb[channel] * (1.f - color.alpha);
        return TextureMappingRgbSampleResult::hit(result);
    }

};

TextureMappingTargetColorResolver::TextureMappingTargetColorResolver(
    const ModelObject &object, const ModelVolume &volume,
    const MixedFilamentManager &mixed, const std::vector<std::string> &physical_colors,
    unsigned int default_runtime_id)
{
    auto impl = std::make_shared<Impl>();
    impl->mesh = volume.mesh_ptr();
    const unsigned int generic_id = resolve_texture_mapping_base_runtime_id(object, volume, default_runtime_id);
    impl->base = resolve_texture_mapping_target_color(generic_id, mixed, physical_colors);
    if (!impl->mesh || !impl->base) {
        m_impl = std::move(impl);
        return;
    }
    for (const auto &triangle : impl->mesh->its.indices) {
        for (int corner = 0; corner < 3; ++corner) {
            if (triangle[corner] < 0 || size_t(triangle[corner]) >= impl->mesh->its.vertices.size() ||
                !impl->mesh->its.vertices[size_t(triangle[corner])].allFinite()) {
                m_impl = std::move(impl);
                return;
            }
        }
    }
    impl->source_data.assign(volume.surface_color_data);
    if (impl->source_data.has_active_source()) {
        if (impl->source_data.validate_for_mesh(impl->mesh->its) != SurfaceColorValidationStatus::Valid) {
            m_impl = std::move(impl);
            return;
        }
        if (impl->source_data.raw_atlas() == nullptr)
            impl->surface = std::make_unique<SurfaceColorSourceResolver>(impl->source_data, impl->mesh->its);
    }
    RgbaFacetsData targets;
    std::vector<bool> none_leaves;
    if (!build_painted_targets(volume, mixed, physical_colors, *impl->base, targets, none_leaves)) {
        m_impl = std::move(impl);
        return;
    }
    if (!targets.empty()) {
        impl->legacy_painted_targets = targets;
        // Keep NONE as a coverage hole internally so a region base can vary
        // inside one original triangle, without rebuilding its MMU split tree.
        for (size_t index = 0; index < none_leaves.size(); ++index)
            if (none_leaves[index]) targets.colors_rgba[index] = 0u;
        if (!impl->paint_data.replace_rgba_facets(std::move(targets), impl->mesh->its)) {
            m_impl = std::move(impl);
            return;
        }
        impl->paint = std::make_unique<SurfaceColorSourceResolver>(impl->paint_data, impl->mesh->its);
        if (!impl->paint->valid()) {
            m_impl = std::move(impl);
            return;
        }
    }
    impl->ready = !impl->surface || impl->surface->valid();
    m_impl = std::move(impl);
}

bool TextureMappingTargetColorResolver::valid() const noexcept { return m_impl && m_impl->ready; }
std::optional<SolverColorRGB> TextureMappingTargetColorResolver::base_rgb() const noexcept
{ return m_impl ? m_impl->base : std::nullopt; }
const RgbaFacetsData *TextureMappingTargetColorResolver::painted_targets() const noexcept
{ return m_impl && !m_impl->legacy_painted_targets.empty() ? &m_impl->legacy_painted_targets : nullptr; }
TextureMappingRgbSampleResult TextureMappingTargetColorResolver::sample_underlay(size_t triangle, const Vec3f &point) const
{ return m_impl ? m_impl->underlay(triangle, point) : TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady); }
TextureMappingRgbSampleResult TextureMappingTargetColorResolver::sample(size_t triangle, const Vec3f &point) const
{ return m_impl ? m_impl->sample(triangle, point) : TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady); }

TextureMappingRgbSampleResult TextureMappingTargetColorResolver::sample_underlay_barycentric(size_t triangle, const Vec3d &weights) const
{ return m_impl ? m_impl->underlay_barycentric(triangle, weights) : TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady); }
TextureMappingRgbSampleResult TextureMappingTargetColorResolver::sample_barycentric(size_t triangle, const Vec3d &weights) const
{ return m_impl ? m_impl->sample_barycentric(triangle, weights) : TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady); }

TextureMappingRgbSampleResult TextureMappingTargetColorResolver::sample_underlay(
    size_t triangle, const Vec3f &point, const SolverColorRGB &region_base) const
{ return m_impl ? m_impl->underlay(triangle, point, &region_base) : TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady); }
TextureMappingRgbSampleResult TextureMappingTargetColorResolver::sample(
    size_t triangle, const Vec3f &point, const SolverColorRGB &region_base) const
{ return m_impl ? m_impl->sample(triangle, point, &region_base) : TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady); }
TextureMappingRgbSampleResult TextureMappingTargetColorResolver::sample_underlay_barycentric(
    size_t triangle, const Vec3d &weights, const SolverColorRGB &region_base) const
{ return m_impl ? m_impl->underlay_barycentric(triangle, weights, &region_base) : TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady); }
TextureMappingRgbSampleResult TextureMappingTargetColorResolver::sample_barycentric(
    size_t triangle, const Vec3d &weights, const SolverColorRGB &region_base) const
{ return m_impl ? m_impl->sample_barycentric(triangle, weights, &region_base) : TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady); }

TextureMappingRgbSampleResult TextureMappingTargetColorResolver::sample_barycentric(
    size_t triangle, const Vec3d &weights, const TextureMappingRegionBaseSnapshot &region_base) const
{ return m_impl ? m_impl->sample_spatial_barycentric(triangle, weights, region_base, nullptr) : TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady); }
TextureMappingRgbSampleResult TextureMappingTargetColorResolver::sample_barycentric(
    size_t triangle, const Vec3d &weights, const TextureMappingRegionBaseSnapshot &region_base, double slice_z) const
{ return m_impl ? m_impl->sample_spatial_barycentric(triangle, weights, region_base, &slice_z) : TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady); }

TextureMappingRgbSampleResult TextureMappingTargetColorResolver::sample_barycentric(
    size_t triangle, const Vec3d &weights, const TextureMappingRegionBaseSnapshot &region_base,
    TextureMappingRegionBaseQueryCursor &cursor) const
{ return m_impl ? m_impl->sample_spatial_barycentric(triangle, weights, region_base, nullptr, &cursor) : TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady); }
TextureMappingRgbSampleResult TextureMappingTargetColorResolver::sample_barycentric(
    size_t triangle, const Vec3d &weights, const TextureMappingRegionBaseSnapshot &region_base,
    double slice_z, TextureMappingRegionBaseQueryCursor &cursor) const
{ return m_impl ? m_impl->sample_spatial_barycentric(triangle, weights, region_base, &slice_z, &cursor) : TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady); }


namespace {
int regional_generic_assignment(const ConfigBase &config)
{
    const ConfigOption *value = config.option("extruder");
    return value != nullptr ? value->getInt() : 0;
}
const ModelInstance *regional_instance(const ModelObject &object, const ModelInstance *requested)
{
    return requested != nullptr ? requested :
        (object.instances.empty() ? nullptr : object.instances.front());
}
void append_region_config_signature(std::ostream &stream, const ConfigBase &config)
{ stream << regional_generic_assignment(config) << ';'; }
void append_region_material_signature(std::ostream &stream, const ModelVolume &volume)
{
    stream << volume.material_id() << ';';
    if (!volume.material_id().empty()) {
        const ModelMaterial *material = volume.material();
        if (material != nullptr) append_region_config_signature(stream, material->config.get());
        else stream << "missing;";
    }
}
void append_region_transform_signature(std::ostream &stream, const Transform3d &matrix)
{
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
            stream << matrix.matrix()(row, column) << ',';
    stream << ';';
}
} // namespace

struct TextureMappingRegionBaseSnapshot::Impl
{
    struct Range {
        double lower;
        double upper;
        std::optional<SolverColorRGB> color;
    };
    struct Modifier {
        Transform3d object_to_local;
        Vec3d lower;
        Vec3d upper;
        double epsilon;
        SolverColorRGB color;
        std::shared_ptr<const TriangleMesh> mesh;
        std::unique_ptr<AABBMesh> tree;
        // A positive-only geometric hint. Sharing workers may replace the face
        // index; every reader still verifies that actual finite triangle.
        std::unique_ptr<std::atomic<int>> boundary_face;
        double cell_radius { 0.0 };
        bool closed { false };

        bool contains(const Vec3d &object_point, int *local_face = nullptr) const
        {
            const Vec3d point = object_to_local * object_point;
            if (!point.allFinite() || (point.array() < lower.array() - epsilon).any() ||
                (point.array() > upper.array() + epsilon).any())
                return false;
            // Include the actual modifier boundary. AABB membership alone is
            // insufficient for rotated/non-box modifiers and large base faces.
            // Adjacent atlas pixels often lie on the same cap triangle. Its
            // distance is an upper bound on the mesh's nearest distance, so a
            // hit proves the same boundary inclusion without a BVH traversal.
            if (local_face != nullptr || boundary_face) {
                const int hinted = local_face != nullptr ? *local_face : boundary_face->load(std::memory_order_relaxed);
                if (hinted >= 0 && size_t(hinted) < mesh->its.indices.size()) {
                    const auto &triangle = mesh->its.indices[size_t(hinted)];
                    const Vec3d closest = AABBTreeIndirect::detail::closest_point_to_triangle<Vec3d>(point,
                        mesh->its.vertices[size_t(triangle[0])].cast<double>(),
                        mesh->its.vertices[size_t(triangle[1])].cast<double>(),
                        mesh->its.vertices[size_t(triangle[2])].cast<double>());
                    const double distance_squared = (point - closest).squaredNorm();
                    if (std::isfinite(distance_squared) && distance_squared <= epsilon * epsilon)
                        return true;
                }
            }
            int nearest_face = -1;
            Vec3d closest;
            if (tree->squared_distance(point, nearest_face, closest) <= epsilon * epsilon) {
                if (nearest_face >= 0 && size_t(nearest_face) < mesh->its.indices.size()) {
                    if (local_face != nullptr) *local_face = nearest_face;
                    else if (boundary_face) boundary_face->store(nearest_face, std::memory_order_relaxed);
                }
                return true;
            }
            const Vec3d direction = Vec3d(1.0, 0.3713906763541037, 0.5291041637319546).normalized();
            const auto hits = tree->query_ray_hits(point, direction);
            size_t crossings = 0;
            for (size_t index = 0; index < hits.size();) {
                const double distance = hits[index].distance();
                size_t end = index + 1;
                // A ray through a shared triangle edge reports several hits.
                // Count one crossing, and exclude a tangent touching both sides.
                const double merge = std::max(epsilon, 4.0 * double(std::numeric_limits<float>::epsilon()) *
                    std::max(1.0, std::abs(distance)));
                bool positive = false, negative = false;
                do {
                    const auto &hit = hits[end - 1];
                    if (hit.is_hit()) {
                        const double cosine = hit.normal().dot(direction);
                        positive |= cosine > 1e-12;
                        negative |= cosine < -1e-12;
                    }
                    if (end == hits.size() || std::abs(hits[end].distance() - distance) > merge)
                        break;
                    ++end;
                } while (true);
                if (distance > epsilon && (positive != negative)) ++crossings;
                index = end;
            }
            return (crossings & 1u) != 0;
        }
    };
    bool ready { false };
    bool overrides { false };
    bool memoization_enabled { false };
    std::optional<SolverColorRGB> base;
    Transform3d part_to_object { Transform3d::Identity() };
    Transform3d part_to_print { Transform3d::Identity() };
    std::vector<Range> ranges;
    std::vector<Modifier> modifiers;
    std::string key;
    Vec3d cell_origin { Vec3d::Zero() };
    Vec3d cell_upper { Vec3d::Zero() };
    double cell_step { 0.0 };
    struct Cell {
        std::array<int, 3> indices;
        bool operator==(const Cell &other) const noexcept { return indices == other.indices; }
    };
    struct CellHash {
        size_t operator()(const Cell &cell) const noexcept {
            size_t hash = 0;
            for (int value : cell.indices)
                hash ^= size_t(value + 2) + size_t(0x9e3779b9u) + (hash << 6) + (hash >> 2);
            return hash;
        }
    };
    // Cache membership, never a color: height-range precedence remains per query.
    // Unknown cells retain the exact point test. The mutex never covers BVH work.
    static constexpr int no_modifier = -1;
    static constexpr int unknown_cell = -2;
    static constexpr size_t max_cached_cells = 64 * 1024;
    mutable std::mutex cell_mutex;
    mutable std::unordered_map<Cell, int, CellHash> cells;

    int exact_modifier(const Vec3d &object_point, TextureMappingRegionBaseQueryCursor *cursor = nullptr) const {
        int selected = no_modifier;
        for (size_t index = 0; index < modifiers.size(); ++index) {
            int *hint = cursor != nullptr && index < cursor->m_boundary_faces.size() ?
                &cursor->m_boundary_faces[index] : nullptr;
            if (modifiers[index].contains(object_point, hint)) selected = int(index);
        }
        return selected;
    }

    int stable_cell_modifier(const Vec3d &center) const {
        const Vec3d object_center = part_to_object * center;
        if (!object_center.allFinite()) return unknown_cell;
        int selected = no_modifier;
        for (size_t index = 0; index < modifiers.size(); ++index) {
            const Modifier &modifier = modifiers[index];
            const Vec3d local_center = modifier.object_to_local * object_center;
            if (!local_center.allFinite() || !std::isfinite(modifier.cell_radius)) return unknown_cell;
            // Eight transformed cube corners define a conservative enclosing
            // sphere. Include arithmetic error and the exact boundary tolerance.
            const double arithmetic = 64.0 * std::numeric_limits<double>::epsilon() *
                std::max({1.0, local_center.cwiseAbs().maxCoeff(),
                    modifier.object_to_local.linear().cwiseAbs().sum() *
                    (object_center.cwiseAbs().maxCoeff() + part_to_object.linear().cwiseAbs().sum() * cell_step)});
            const double radius = modifier.cell_radius * (1.0 + 1e-12) + modifier.epsilon + arithmetic;
            if (!std::isfinite(radius)) return unknown_cell;
            // Entirely outside the modifier AABB is an immediate exact exclusion.
            if ((local_center.array() + radius < modifier.lower.array() - modifier.epsilon).any() ||
                (local_center.array() - radius > modifier.upper.array() + modifier.epsilon).any()) continue;
            // Open surfaces do not define a stable inside region. Keep their
            // historical ray-query behavior rather than memoizing a silhouette.
            if (!modifier.closed) return unknown_cell;
            const double distance_squared = modifier.tree->squared_distance(local_center);
            if (!std::isfinite(distance_squared) || distance_squared <= radius * radius) return unknown_cell;
            if (modifier.contains(object_center)) selected = int(index);
        }
        return selected;
    }

    int modifier_at(const Vec3d &point, const Vec3d &object_point,
                    TextureMappingRegionBaseQueryCursor *cursor = nullptr) const {
        if (modifiers.empty()) return no_modifier;
        if (!(cell_step > 0.0) || !std::isfinite(cell_step) ||
            (point.array() < cell_origin.array() - cell_step).any() ||
            (point.array() > cell_upper.array() + cell_step).any()) return exact_modifier(object_point, cursor);
        Cell cell;
        for (int axis = 0; axis < 3; ++axis) {
            const double coordinate = std::floor((point[axis] - cell_origin[axis]) / cell_step);
            if (!std::isfinite(coordinate) || coordinate < -2.0 || coordinate > 66.0)
                return exact_modifier(object_point, cursor);
            cell.indices[size_t(axis)] = int(coordinate);
        }
        if (cursor != nullptr && cursor->m_has_cell && cursor->m_cell == cell.indices) {
            // Reuse only the proof for the cell. Unknown membership is never
            // replaced by the classification of an earlier point in that cell.
            return cursor->m_membership == unknown_cell ? exact_modifier(object_point, cursor) : cursor->m_membership;
        }
        int membership = unknown_cell;
        bool found = false;
        bool full = false;
        {
            std::lock_guard<std::mutex> lock(cell_mutex);
            const auto entry = cells.find(cell);
            found = entry != cells.end();
            if (found) membership = entry->second;
            else full = cells.size() >= max_cached_cells;
        }
        if (!found && !full) {
            Vec3d center;
            for (int axis = 0; axis < 3; ++axis)
                center[axis] = cell_origin[axis] + (double(cell.indices[size_t(axis)]) + 0.5) * cell_step;
            membership = stable_cell_modifier(center);
            try {
                std::lock_guard<std::mutex> lock(cell_mutex);
                if (cells.size() < max_cached_cells) cells.emplace(cell, membership);
            } catch (const std::bad_alloc &) {
                // Memoization is optional; the validated geometry remains usable.
            }
        }
        if (cursor != nullptr) {
            cursor->m_cell = cell.indices;
            cursor->m_membership = membership;
            cursor->m_has_cell = true;
        }
        return membership == unknown_cell ? exact_modifier(object_point, cursor) : membership;
    }

    TextureMappingRgbSampleResult sample(const Vec3d &point, double print_z,
                                        TextureMappingRegionBaseQueryCursor *cursor = nullptr) const {
        if (!ready || !base) return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
        if (!point.allFinite() || !std::isfinite(print_z))
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
        const Vec3d object_point = part_to_object * point;
        if (!object_point.allFinite()) return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
        SolverColorRGB color = *base;
        for (const Range &range : ranges)
            if (print_z >= range.lower && print_z < range.upper) {
                if (range.color) color = *range.color;
                break;
            }
        const int modifier = modifier_at(point, object_point, cursor);
        if (modifier >= 0) color = modifiers[size_t(modifier)].color;
        return TextureMappingRgbSampleResult::hit(color);
    }
};

std::string TextureMappingRegionBaseSnapshot::signature_for(
    const ModelObject &object, const ModelVolume &volume, const MixedFilamentManager &mixed,
    const std::vector<std::string> &physical_colors, unsigned int default_runtime_id,
    const ModelInstance *instance)
{
    std::ostringstream stream;
    stream << std::setprecision(std::numeric_limits<double>::max_digits10)
           << object.id().id << ';' << volume.id().id << ';' << volume.mesh_ptr().get() << ';' << default_runtime_id << ';';
    append_region_config_signature(stream, object.config.get());
    append_region_config_signature(stream, volume.config.get());
    append_region_material_signature(stream, volume);
    append_region_transform_signature(stream, volume.get_matrix());
    if (const ModelInstance *selected = regional_instance(object, instance)) {
        stream << selected->id().id << ';';
        append_region_transform_signature(stream, selected->get_matrix());
    } else stream << "identity-instance;";
    for (const auto &range : object.layer_config_ranges) {
        stream << range.first.first << ',' << range.first.second << ':';
        append_region_config_signature(stream, range.second.get());
    }
    ModelVolumePtrs ordered = object.volumes;
    model_volumes_sort_by_id(ordered);
    for (const ModelVolume *modifier : ordered) {
        if (modifier == nullptr || !modifier->is_modifier() || !(volume.id() < modifier->id())) continue;
        stream << modifier->id().id << ';' << modifier->mesh_ptr().get() << ';';
        append_region_config_signature(stream, modifier->config.get());
        append_region_material_signature(stream, *modifier);
        append_region_transform_signature(stream, modifier->get_matrix());
    }
    const size_t count = mixed.total_filaments(physical_colors.size());
    for (size_t id = 1; id <= count; ++id) {
        const auto color = id <= std::numeric_limits<unsigned int>::max() ?
            resolve_texture_mapping_target_color(unsigned(id), mixed, physical_colors) : std::nullopt;
        if (color) stream << (*color)[0] << ',' << (*color)[1] << ',' << (*color)[2] << ';';
        else stream << "invalid-color;";
    }
    return stream.str();
}

TextureMappingRegionBaseSnapshot::TextureMappingRegionBaseSnapshot(
    const ModelObject &object, const ModelVolume &volume, const MixedFilamentManager &mixed,
    const std::vector<std::string> &physical_colors, unsigned int default_runtime_id,
    const ModelInstance *instance)
    : TextureMappingRegionBaseSnapshot(object, volume, mixed, physical_colors, default_runtime_id, instance, true)
{}

TextureMappingRegionBaseSnapshot::TextureMappingRegionBaseSnapshot(
    const ModelObject &object, const ModelVolume &volume, const MixedFilamentManager &mixed,
    const std::vector<std::string> &physical_colors, unsigned int default_runtime_id,
    const ModelInstance *instance, bool enable_cell_cache)
{
    auto impl = std::make_shared<Impl>();
    m_impl = impl;
    impl->memoization_enabled = enable_cell_cache;
    impl->key = signature_for(object, volume, mixed, physical_colors, default_runtime_id, instance);
    impl->base = resolve_texture_mapping_target_color(
        resolve_texture_mapping_base_runtime_id(object, volume, default_runtime_id), mixed, physical_colors);
    if (!impl->base || !volume.is_model_part()) return;
    impl->part_to_object = volume.get_matrix();
    const ModelInstance *selected = regional_instance(object, instance);
    impl->part_to_print = (selected != nullptr ? selected->get_matrix() : Transform3d::Identity()) * impl->part_to_object;
    if (!impl->part_to_object.matrix().allFinite() || !impl->part_to_print.matrix().allFinite()) return;
    if (enable_cell_cache && volume.mesh_ptr() && !volume.mesh().its.vertices.empty()) {
        impl->cell_origin = Vec3d::Constant(std::numeric_limits<double>::infinity());
        impl->cell_upper = -impl->cell_origin;
        bool finite_bounds = true;
        for (const Vec3f &vertex : volume.mesh().its.vertices) {
            if (!vertex.allFinite()) { finite_bounds = false; break; }
            impl->cell_origin = impl->cell_origin.cwiseMin(vertex.cast<double>());
            impl->cell_upper = impl->cell_upper.cwiseMax(vertex.cast<double>());
        }
        if (finite_bounds) {
            const double step = (impl->cell_upper - impl->cell_origin).maxCoeff() / 64.0;
            if (std::isfinite(step) && step > 0.0) impl->cell_step = step;
        }
    }
    const auto config_color = [&](const ConfigBase &config, std::optional<SolverColorRGB> &color) {
        const int id = regional_generic_assignment(config);
        if (id < 0) return false;
        if (id != 0) {
            color = resolve_texture_mapping_target_color(unsigned(id), mixed, physical_colors);
            if (!color) return false;
        }
        return true;
    };
    // Match PrintApply::LayerRanges: first lexicographic input trims later
    // overlaps. Gaps inherit the base; the upper boundary belongs to next range.
    double last_z = 0.0;
    for (const auto &range : object.layer_config_ranges) {
        const double lower = range.first.first, upper = range.first.second;
        if (!std::isfinite(lower) || !std::isfinite(upper)) return;
        if (upper <= last_z) continue;
        const double begin = std::max(lower, 0.0);
        if (begin > last_z + EPSILON) last_z = begin;
        if (upper > last_z + EPSILON) {
            std::optional<SolverColorRGB> color;
            if (!config_color(range.second.get(), color)) return;
            impl->ranges.push_back({ last_z, upper, color });
            impl->overrides |= color.has_value();
            last_z = upper;
        }
    }
    ModelVolumePtrs ordered = object.volumes;
    model_volumes_sort_by_id(ordered);
    for (const ModelVolume *volume_modifier : ordered) {
        if (volume_modifier == nullptr || !volume_modifier->is_modifier() ||
            !(volume.id() < volume_modifier->id())) continue;
        std::optional<SolverColorRGB> color;
        if (!config_color(volume_modifier->config.get(), color)) return;
        if (!volume_modifier->material_id().empty()) {
            const ModelMaterial *material = volume_modifier->material();
            if (material == nullptr || !config_color(material->config.get(), color)) return;
        }
        if (!color) continue;
        Impl::Modifier modifier;
        modifier.mesh = volume_modifier->mesh_ptr();
        const Transform3d transform = volume_modifier->get_matrix();
        if (!modifier.mesh || modifier.mesh->its.indices.empty() || !transform.matrix().allFinite() ||
            std::abs(transform.linear().determinant()) <= 1e-15) return;
        modifier.object_to_local = transform.inverse();
        modifier.color = *color;
        modifier.lower = Vec3d::Constant(std::numeric_limits<double>::infinity());
        modifier.upper = -modifier.lower;
        for (const auto &vertex : modifier.mesh->its.vertices) {
            if (!vertex.allFinite()) return;
            modifier.lower = modifier.lower.cwiseMin(vertex.cast<double>());
            modifier.upper = modifier.upper.cwiseMax(vertex.cast<double>());
        }
        for (const auto &triangle : modifier.mesh->its.indices)
            for (int corner = 0; corner < 3; ++corner)
                if (triangle[corner] < 0 || size_t(triangle[corner]) >= modifier.mesh->its.vertices.size()) return;
        modifier.epsilon = 1e-8 * std::max(1.0, (modifier.upper - modifier.lower).norm());
        modifier.tree = std::make_unique<AABBMesh>(*modifier.mesh);
        if (enable_cell_cache) modifier.boundary_face = std::make_unique<std::atomic<int>>(-1);
        modifier.closed = impl->cell_step > 0.0 && its_num_open_edges(modifier.mesh->its) == 0;
        if (impl->cell_step > 0.0) {
            const Matrix3d linear = modifier.object_to_local.linear() * impl->part_to_object.linear();
            for (int corner = 0; corner < 8; ++corner) {
                const Vec3d offset((corner & 1) ? 0.5 : -0.5, (corner & 2) ? 0.5 : -0.5,
                                  (corner & 4) ? 0.5 : -0.5);
                modifier.cell_radius = std::max(modifier.cell_radius, (linear * (offset * impl->cell_step)).norm());
            }
        }
        impl->modifiers.push_back(std::move(modifier));
        impl->overrides = true;
    }
    impl->ready = true;
}

bool TextureMappingRegionBaseSnapshot::valid() const noexcept { return m_impl && m_impl->ready; }
bool TextureMappingRegionBaseSnapshot::has_overrides() const noexcept { return m_impl && m_impl->overrides; }
std::optional<SolverColorRGB> TextureMappingRegionBaseSnapshot::base_rgb() const noexcept
{ return m_impl ? m_impl->base : std::nullopt; }
const std::string &TextureMappingRegionBaseSnapshot::signature() const noexcept { return m_impl->key; }
TextureMappingRgbSampleResult TextureMappingRegionBaseSnapshot::sample(const Vec3d &mesh_local_point) const
{
    if (!valid()) return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
    if (!mesh_local_point.allFinite())
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
    const Vec3d print_point = m_impl->part_to_print * mesh_local_point;
    if (!print_point.allFinite())
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
    return m_impl->sample(mesh_local_point, print_point.z());
}
TextureMappingRgbSampleResult TextureMappingRegionBaseSnapshot::sample_at_print_z(
    const Vec3d &mesh_local_point, double slice_z) const
{
    return m_impl ? m_impl->sample(mesh_local_point, slice_z) :
        TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
}

bool TextureMappingRegionBaseSnapshot::bind_cursor(TextureMappingRegionBaseQueryCursor &cursor) const
{
    if (!valid()) { cursor.reset(); return false; }
    if (cursor.m_owner.get() != m_impl.get() ||
        (m_impl->memoization_enabled && cursor.m_boundary_faces.size() != m_impl->modifiers.size())) {
        cursor.reset();
        try {
            if (m_impl->memoization_enabled) cursor.m_boundary_faces.assign(m_impl->modifiers.size(), -1);
            cursor.m_owner = m_impl;
        } catch (const std::bad_alloc &) {
            // An optional worker cache cannot make an otherwise valid preview fail.
            cursor.reset();
            return false;
        }
    }
    return m_impl->memoization_enabled;
}
TextureMappingRgbSampleResult TextureMappingRegionBaseSnapshot::sample(
    const Vec3d &mesh_local_point, TextureMappingRegionBaseQueryCursor &cursor) const
{
    const bool use_cursor = bind_cursor(cursor);
    if (!valid()) return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
    if (!mesh_local_point.allFinite())
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
    const Vec3d print_point = m_impl->part_to_print * mesh_local_point;
    if (!print_point.allFinite())
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
    return m_impl->sample(mesh_local_point, print_point.z(), use_cursor ? &cursor : nullptr);
}
TextureMappingRgbSampleResult TextureMappingRegionBaseSnapshot::sample_at_print_z(
    const Vec3d &mesh_local_point, double slice_z, TextureMappingRegionBaseQueryCursor &cursor) const
{
    const bool use_cursor = bind_cursor(cursor);
    return m_impl ? m_impl->sample(mesh_local_point, slice_z, use_cursor ? &cursor : nullptr) :
        TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
}

struct TextureMappingTargetColorResolverCache::Impl {
    using Palette = std::vector<std::optional<SolverColorRGB>>;
    struct Entry {
        const ModelObject *object;
        const ModelVolume *volume;
        ObjectID object_id;
        ObjectID volume_id;
        std::shared_ptr<const TriangleMesh> mesh;
        ObjectBase::Timestamp source_timestamp;
        ObjectBase::Timestamp paint_timestamp;
        unsigned int base_runtime_id;
        Palette palette;
        std::shared_ptr<const TextureMappingTargetColorResolver> resolver;
    };
    std::vector<Entry> entries;
};

TextureMappingTargetColorResolverCache::TextureMappingTargetColorResolverCache()
    : m_impl(std::make_unique<Impl>()) {}
TextureMappingTargetColorResolverCache::~TextureMappingTargetColorResolverCache() = default;
void TextureMappingTargetColorResolverCache::clear() noexcept { m_impl->entries.clear(); }
size_t TextureMappingTargetColorResolverCache::size() const noexcept { return m_impl->entries.size(); }

std::shared_ptr<const TextureMappingTargetColorResolver> TextureMappingTargetColorResolverCache::resolve(
    const ModelObject &object, const ModelVolume &volume, const MixedFilamentManager &mixed,
    const std::vector<std::string> &physical_colors, unsigned int default_runtime_id)
{
    const unsigned int base_id = resolve_texture_mapping_base_runtime_id(object, volume, default_runtime_id);
    Impl::Palette palette;
    const size_t color_count = mixed.total_filaments(physical_colors.size());
    palette.reserve(color_count);
    for (size_t id = 1; id <= color_count; ++id)
        palette.push_back(id <= std::numeric_limits<unsigned int>::max() ?
            resolve_texture_mapping_target_color(unsigned(id), mixed, physical_colors) : std::nullopt);
    const auto mesh = volume.mesh_ptr();
    auto entry = std::find_if(m_impl->entries.begin(), m_impl->entries.end(),
        [&](const Impl::Entry &value) { return value.object == &object && value.volume == &volume; });
    if (entry != m_impl->entries.end() && entry->object_id == object.id() && entry->volume_id == volume.id() &&
        entry->mesh == mesh && entry->source_timestamp == volume.surface_color_data.timestamp() &&
        entry->paint_timestamp == volume.mmu_segmentation_facets.timestamp() &&
        entry->base_runtime_id == base_id && entry->palette == palette)
        return entry->resolver;

    auto resolver = std::make_shared<const TextureMappingTargetColorResolver>(
        object, volume, mixed, physical_colors, default_runtime_id);
    // A malformed source must still fail at the caller; never publish a stale
    // or partially prepared snapshot as a successful entry.
    if (resolver->valid()) {
        Impl::Entry value { &object, &volume, object.id(), volume.id(), mesh,
            volume.surface_color_data.timestamp(), volume.mmu_segmentation_facets.timestamp(),
            base_id, std::move(palette), resolver };
        if (entry == m_impl->entries.end())
            m_impl->entries.push_back(std::move(value));
        else
            *entry = std::move(value);
    }
    return resolver;
}
} // namespace Slic3r
