#include "ImageProjectionRawAtlas.hpp"

#include "TriangleMesh.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace Slic3r {
namespace {

constexpr uint32_t kMaximumMergedWidth = 8192;

bool valid_triangle(const indexed_triangle_set &mesh, size_t triangle_index)
{
    const auto &triangle = mesh.indices[triangle_index];
    return triangle[0] >= 0 && triangle[1] >= 0 && triangle[2] >= 0 &&
           size_t(triangle[0]) < mesh.vertices.size() &&
           size_t(triangle[1]) < mesh.vertices.size() &&
           size_t(triangle[2]) < mesh.vertices.size();
}

bool project_vertex(const Vec3d &world, const ImageProjectionParameters &parameters, Vec2d &uv)
{
    const Vec4d clip = parameters.view_projection * Vec4d(world.x(), world.y(), world.z(), 1.0);
    if (!clip.allFinite() || clip.w() <= 1e-12)
        return false;
    const Vec3d ndc = clip.head<3>() / clip.w();
    if (!ndc.allFinite() || ndc.z() < -1.0 || ndc.z() > 1.0)
        return false;
    const Vec2d screen(
        double(parameters.viewport_xywh[0]) + (ndc.x() * 0.5 + 0.5) * double(parameters.viewport_xywh[2]),
        double(parameters.viewport_xywh[1]) + (1.0 - (ndc.y() * 0.5 + 0.5)) * double(parameters.viewport_xywh[3]));
    const ImageProjectionOverlay &overlay = parameters.overlay;
    const Vec2d center(overlay.left_px + overlay.width_px * 0.5,
                       overlay.top_px + overlay.height_px * 0.5);
    const double angle = -overlay.rotation_radians;
    const Vec2d delta = screen - center;
    const Vec2d local(delta.x() * std::cos(angle) - delta.y() * std::sin(angle),
                      delta.x() * std::sin(angle) + delta.y() * std::cos(angle));
    uv = Vec2d((local.x() + overlay.width_px * 0.5) / overlay.width_px,
               (local.y() + overlay.height_px * 0.5) / overlay.height_px);
    return uv.allFinite();
}

void copy_image_region(const RawAtlasInput &source, RawAtlasInput &target, size_t x_offset)
{
    const size_t channels = source.channels;
    for (size_t y = 0; y < source.height; ++y) {
        const size_t source_pixel = y * source.width;
        const size_t target_pixel = y * target.width + x_offset;
        std::copy_n(source.bytes.begin() + source_pixel * channels,
                    size_t(source.width) * channels,
                    target.bytes.begin() + target_pixel * channels);
        if (source.mask.empty())
            std::fill_n(target.mask.begin() + target_pixel, source.width, uint8_t(255));
        else
            std::copy_n(source.mask.begin() + source_pixel, source.width,
                        target.mask.begin() + target_pixel);
    }
}

} // namespace

ImageProjectionRawAtlasResult project_raw_filament_offset_atlas_to_mesh(
    const ImageMapRawFilamentOffsetAtlas &source,
    const indexed_triangle_set &mesh,
    const ImageProjectionParameters &parameters,
    const ImageProjectionCancelFn &should_cancel)
{
    ImageProjectionRawAtlasResult result;
    if (!source.valid() || source.channels < 2 || source.channels > 4 ||
        source.offsets.size() != size_t(source.width) * source.height * source.channels ||
        source.mask.size() != size_t(source.width) * source.height) {
        result.status = ImageProjectionStatus::InvalidRaster;
        return result;
    }
    if (mesh.indices.empty() || mesh.vertices.empty()) {
        result.status = ImageProjectionStatus::InvalidMesh;
        return result;
    }
    if (!parameters.mesh_to_world.matrix().allFinite() ||
        !parameters.view_projection.allFinite() ||
        !parameters.camera_forward_world.allFinite() ||
        parameters.camera_forward_world.squaredNorm() <= 1e-12 ||
        !parameters.overlay.valid() ||
        parameters.viewport_xywh[2] <= 0 || parameters.viewport_xywh[3] <= 0) {
        result.status = ImageProjectionStatus::InvalidParameters;
        return result;
    }

    RawAtlasInput projected;
    // A transparent texel frame lets the preview clamp outside the projected
    // rectangle without stretching the edge colors across the whole face.
    projected.width = source.width + 2;
    projected.height = source.height + 2;
    projected.channels = source.channels;
    const size_t padded_pixels = size_t(projected.width) * projected.height;
    projected.bytes.assign(padded_pixels * projected.channels, 0);
    projected.mask.assign(padded_pixels, 0);
    for (size_t y = 0; y < source.height; ++y) {
        const size_t src = y * source.width;
        const size_t dst = (y + 1) * projected.width + 1;
        std::copy_n(source.offsets.begin() + src * source.channels,
                    size_t(source.width) * source.channels,
                    projected.bytes.begin() + dst * projected.channels);
        std::copy_n(source.mask.begin() + src, source.width,
                    projected.mask.begin() + dst);
    }
    projected.channel_semantics = image_map_raw_filament_channel_keys(
        source.filaments.size() == source.channels ? source.filaments :
            image_map_raw_filaments_for_channels(source.filaments, source.channels));
    projected.metadata_json = source.metadata_json;
    projected.triangle_uvs.resize(mesh.indices.size());

    const Vec3d camera_forward = parameters.camera_forward_world.normalized();
    const double orientation = parameters.mesh_to_world.linear().determinant() < 0.0 ? -1.0 : 1.0;
    for (size_t triangle_index = 0; triangle_index < mesh.indices.size(); ++triangle_index) {
        if (should_cancel && should_cancel()) {
            result.status = ImageProjectionStatus::Canceled;
            return result;
        }
        if (!valid_triangle(mesh, triangle_index)) {
            result.status = ImageProjectionStatus::InvalidMesh;
            return result;
        }
        const auto &indices = mesh.indices[triangle_index];
        const std::array<Vec3d, 3> world = {
            parameters.mesh_to_world * mesh.vertices[size_t(indices[0])].cast<double>(),
            parameters.mesh_to_world * mesh.vertices[size_t(indices[1])].cast<double>(),
            parameters.mesh_to_world * mesh.vertices[size_t(indices[2])].cast<double>()
        };
        Vec3d normal = (world[1] - world[0]).cross(world[2] - world[0]);
        if (!normal.allFinite() || normal.squaredNorm() <= 1e-12)
            continue;
        normal.normalize();
        normal *= orientation;
        if (parameters.front_faces_only &&
            normal.dot(camera_forward) > parameters.front_face_max_dot)
            continue;
        SurfaceTriangleUv &triangle_uv = projected.triangle_uvs[triangle_index];
        bool projected_all = true;
        Vec2d uv_min = Vec2d::Constant(std::numeric_limits<double>::infinity());
        Vec2d uv_max = Vec2d::Constant(-std::numeric_limits<double>::infinity());
        for (size_t corner = 0; corner < 3; ++corner) {
            Vec2d uv;
            if (!project_vertex(world[corner], parameters, uv)) {
                projected_all = false;
                break;
            }
            uv_min = uv_min.cwiseMin(uv);
            uv_max = uv_max.cwiseMax(uv);
            triangle_uv.uv[corner] = Vec2f(
                float((1.0 + uv.x() * double(source.width - 1)) / double(projected.width - 1)),
                float((1.0 + uv.y() * double(source.height - 1)) / double(projected.height - 1)));
        }
        if (projected_all && uv_min.x() <= 1.0 && uv_min.y() <= 1.0 &&
            uv_max.x() >= 0.0 && uv_max.y() >= 0.0) {
            triangle_uv.valid = 1;
            ++result.projected_triangle_count;
        }
    }
    if (result.projected_triangle_count == 0 || !projected.valid()) {
        result.status = ImageProjectionStatus::InvalidParameters;
        return result;
    }
    result.status = ImageProjectionStatus::Success;
    result.atlas = std::move(projected);
    return result;
}

std::optional<RawAtlasInput> merge_raw_atlas_projections(
    const RawAtlasInput &current, RawAtlasInput incoming)
{
    if (!incoming.valid())
        return std::nullopt;
    if (current.empty())
        return incoming;
    if (!current.valid() || current.channels != incoming.channels ||
        current.channel_semantics != incoming.channel_semantics ||
        current.triangle_uvs.size() != incoming.triangle_uvs.size() ||
        current.width > kMaximumMergedWidth - incoming.width)
        return std::nullopt;

    RawAtlasInput merged;
    merged.width = current.width + incoming.width;
    merged.height = std::max(current.height, incoming.height);
    merged.channels = current.channels;
    merged.channel_semantics = current.channel_semantics;
    const size_t pixel_count = size_t(merged.width) * merged.height;
    merged.bytes.resize(pixel_count * merged.channels);
    merged.mask.resize(pixel_count);
    copy_image_region(current, merged, 0);
    copy_image_region(incoming, merged, current.width);
    merged.triangle_uvs = current.triangle_uvs;
    auto remap_uv = [&](SurfaceTriangleUv &triangle, uint32_t width, uint32_t height, uint32_t left) {
        if (triangle.valid == 0)
            return;
        for (Vec2f &uv : triangle.uv) {
            uv.x() = (float(left) + uv.x() * float(width - 1)) / float(merged.width - 1);
            uv.y() = uv.y() * float(height - 1) / float(merged.height - 1);
        }
    };
    for (SurfaceTriangleUv &triangle : merged.triangle_uvs)
        remap_uv(triangle, current.width, current.height, 0);
    for (size_t index = 0; index < incoming.triangle_uvs.size(); ++index) {
        if (incoming.triangle_uvs[index].valid == 0)
            continue;
        SurfaceTriangleUv triangle = incoming.triangle_uvs[index];
        remap_uv(triangle, incoming.width, incoming.height, current.width);
        merged.triangle_uvs[index] = std::move(triangle);
    }
    try {
        nlohmann::json metadata;
        metadata["format"] = "projected_raw_filament_offset_atlas";
        metadata["sources"] = nlohmann::json::array({
            nlohmann::json::parse(current.metadata_json),
            nlohmann::json::parse(incoming.metadata_json)
        });
        merged.metadata_json = metadata.dump();
    } catch (const nlohmann::json::exception &) {
        return std::nullopt;
    }
    return merged.valid() ? std::optional<RawAtlasInput>(std::move(merged)) : std::nullopt;
}

TextureMappingRgbSampleResult sample_projected_raw_atlas(
    const RawAtlasInput &atlas,
    const indexed_triangle_set &mesh,
    size_t triangle_index,
    const Vec3f &mesh_local_point)
{
    if (triangle_index >= mesh.indices.size() ||
        triangle_index >= atlas.triangle_uvs.size() ||
        !valid_triangle(mesh, triangle_index) ||
        atlas.width == 0 || atlas.height == 0 || atlas.channels == 0 || atlas.channels > 4)
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
    const SurfaceTriangleUv &triangle_uv = atlas.triangle_uvs[triangle_index];
    if (triangle_uv.valid == 0)
        return TextureMappingRgbSampleResult::miss();
    const auto &indices = mesh.indices[triangle_index];
    const Vec3f a = mesh.vertices[size_t(indices[0])];
    const Vec3f ab = mesh.vertices[size_t(indices[1])] - a;
    const Vec3f ac = mesh.vertices[size_t(indices[2])] - a;
    const Vec3f ap = mesh_local_point - a;
    const float d00 = ab.dot(ab), d01 = ab.dot(ac), d11 = ac.dot(ac);
    const float d20 = ap.dot(ab), d21 = ap.dot(ac);
    const float denominator = d00 * d11 - d01 * d01;
    if (!std::isfinite(denominator) || std::abs(denominator) <= 1e-16f)
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
    const float v = (d11 * d20 - d01 * d21) / denominator;
    const float w = (d00 * d21 - d01 * d20) / denominator;
    const float u = 1.f - v - w;
    const Vec2f uv = u * triangle_uv.uv[0] + v * triangle_uv.uv[1] + w * triangle_uv.uv[2];
    if (!uv.allFinite())
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidUv);
    if (uv.x() < 0.f || uv.x() > 1.f || uv.y() < 0.f || uv.y() > 1.f)
        return TextureMappingRgbSampleResult::miss();
    const float x = uv.x() * float(atlas.width - 1);
    const float y = uv.y() * float(atlas.height - 1);
    const size_t x0 = std::min<size_t>(size_t(std::floor(x)), atlas.width - 1);
    const size_t y0 = std::min<size_t>(size_t(std::floor(y)), atlas.height - 1);
    const size_t x1 = std::min<size_t>(x0 + 1, atlas.width - 1);
    const size_t y1 = std::min<size_t>(y0 + 1, atlas.height - 1);
    const float tx = x - float(x0), ty = y - float(y0);
    auto interpolate = [&](const std::vector<uint8_t> &bytes, size_t channel, size_t stride) {
        const float c00 = float(bytes[(y0 * atlas.width + x0) * stride + channel]);
        const float c10 = float(bytes[(y0 * atlas.width + x1) * stride + channel]);
        const float c01 = float(bytes[(y1 * atlas.width + x0) * stride + channel]);
        const float c11 = float(bytes[(y1 * atlas.width + x1) * stride + channel]);
        return ((c00 + (c10 - c00) * tx) * (1.f - ty) +
                (c01 + (c11 - c01) * tx) * ty) / 255.f;
    };
    const size_t pixel_count = size_t(atlas.width) * atlas.height;
    if (atlas.bytes.size() != pixel_count * atlas.channels ||
        (!atlas.mask.empty() && atlas.mask.size() != pixel_count))
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
    if (!atlas.mask.empty() && interpolate(atlas.mask, 0, 1) < 0.5f)
        return TextureMappingRgbSampleResult::miss();
    std::array<float, 4> values { { 0.f, 0.f, 0.f, 0.f } };
    for (size_t channel = 0; channel < atlas.channels; ++channel)
        values[channel] = std::clamp(interpolate(atlas.bytes, channel, atlas.channels), 0.f, 1.f);
    return TextureMappingRgbSampleResult::raw_hit(values, uint8_t(atlas.channels));
}

TextureMappingRgbSampleResult sample_projected_raw_atlas_barycentric(
    const RawAtlasInput &atlas,
    const indexed_triangle_set &mesh,
    size_t triangle_index,
    const Vec3d &input)
{
    if (triangle_index >= mesh.indices.size() ||
        triangle_index >= atlas.triangle_uvs.size() ||
        !valid_triangle(mesh, triangle_index) ||
        atlas.width == 0 || atlas.height == 0 || atlas.channels == 0 || atlas.channels > 4)
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
    if (!input.allFinite() || std::abs(input.sum() - 1.0) > 1e-8 ||
        input.minCoeff() < -1e-4 || input.maxCoeff() > 1.0001)
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
    Vec3d weights = input.cwiseMax(0.0).cwiseMin(1.0);
    weights /= weights.sum();
    const auto &indices = mesh.indices[triangle_index];
    const Vec3d a = mesh.vertices[size_t(indices[0])].cast<double>();
    const Vec3d ab = mesh.vertices[size_t(indices[1])].cast<double>() - a;
    const Vec3d ac = mesh.vertices[size_t(indices[2])].cast<double>() - a;
    const double area_squared = ab.cross(ac).squaredNorm();
    if (!std::isfinite(area_squared) || area_squared <= 0.0)
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
    const SurfaceTriangleUv &triangle_uv = atlas.triangle_uvs[triangle_index];
    if (triangle_uv.valid == 0)
        return TextureMappingRgbSampleResult::miss();
    const Vec2d uv = weights.x() * triangle_uv.uv[0].cast<double>() +
        weights.y() * triangle_uv.uv[1].cast<double>() + weights.z() * triangle_uv.uv[2].cast<double>();
    if (!uv.allFinite())
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidUv);
    if (uv.x() < 0.0 || uv.x() > 1.0 || uv.y() < 0.0 || uv.y() > 1.0)
        return TextureMappingRgbSampleResult::miss();
    const double x = uv.x() * double(atlas.width - 1);
    const double y = uv.y() * double(atlas.height - 1);
    const size_t x0 = std::min<size_t>(size_t(std::floor(x)), atlas.width - 1);
    const size_t y0 = std::min<size_t>(size_t(std::floor(y)), atlas.height - 1);
    const size_t x1 = std::min<size_t>(x0 + 1, atlas.width - 1);
    const size_t y1 = std::min<size_t>(y0 + 1, atlas.height - 1);
    const double tx = x - double(x0), ty = y - double(y0);
    auto interpolate = [&](const std::vector<uint8_t> &bytes, size_t channel, size_t stride) {
        const double c00 = double(bytes[(y0 * atlas.width + x0) * stride + channel]);
        const double c10 = double(bytes[(y0 * atlas.width + x1) * stride + channel]);
        const double c01 = double(bytes[(y1 * atlas.width + x0) * stride + channel]);
        const double c11 = double(bytes[(y1 * atlas.width + x1) * stride + channel]);
        return ((c00 + (c10 - c00) * tx) * (1.0 - ty) +
                (c01 + (c11 - c01) * tx) * ty) / 255.0;
    };
    const size_t pixel_count = size_t(atlas.width) * atlas.height;
    if (atlas.bytes.size() != pixel_count * atlas.channels ||
        (!atlas.mask.empty() && atlas.mask.size() != pixel_count))
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidSource);
    if (!atlas.mask.empty() && interpolate(atlas.mask, 0, 1) < 0.5)
        return TextureMappingRgbSampleResult::miss();
    std::array<float, 4> values { { 0.0, 0.0, 0.0, 0.0 } };
    for (size_t channel = 0; channel < atlas.channels; ++channel)
        values[channel] = float(std::clamp(interpolate(atlas.bytes, channel, atlas.channels), 0.0, 1.0));
    return TextureMappingRgbSampleResult::raw_hit(values, uint8_t(atlas.channels));
}

bool encode_projected_raw_atlas(const RawAtlasInput &atlas, std::vector<uint8_t> &bytes)
{
    bytes.clear();
    constexpr size_t maximum_bytes = size_t(256) * 1024 * 1024;
    if (!atlas.valid() || atlas.width > 8192 || atlas.height > 8192 ||
        atlas.channels > 4 || atlas.triangle_uvs.size() > 10000000 ||
        atlas.top_surface_slots.size() > 64 || atlas.top_surface_depths.size() > 64 ||
        atlas.channel_semantics.size() > 4 || atlas.metadata_json.size() > 1024 * 1024 ||
        atlas.bytes.size() + atlas.mask.size() > maximum_bytes)
        return false;
    for (const std::string &semantic : atlas.channel_semantics)
        if (semantic.size() > 4096)
            return false;

    auto append_u32 = [&bytes](uint32_t value) {
        for (unsigned int shift = 0; shift < 32; shift += 8)
            bytes.push_back(uint8_t(value >> shift));
    };
    auto append_float = [&append_u32](float value) {
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        append_u32(bits);
    };
    const char magic[] = "CPRAW001";
    bytes.insert(bytes.end(), magic, magic + 8);
    append_u32(atlas.width);
    append_u32(atlas.height);
    append_u32(atlas.channels);
    append_u32(uint32_t(atlas.channel_semantics.size()));
    append_u32(uint32_t(atlas.triangle_uvs.size()));
    append_u32(uint32_t(atlas.top_surface_slots.size()));
    append_u32(uint32_t(atlas.top_surface_depths.size()));
    append_u32(uint32_t(atlas.metadata_json.size()));
    append_u32(atlas.mask.empty() ? 0u : 1u);
    for (const std::string &semantic : atlas.channel_semantics) {
        append_u32(uint32_t(semantic.size()));
        bytes.insert(bytes.end(), semantic.begin(), semantic.end());
    }
    bytes.insert(bytes.end(), atlas.metadata_json.begin(), atlas.metadata_json.end());
    for (const SurfaceTriangleUv &triangle : atlas.triangle_uvs) {
        bytes.push_back(triangle.valid);
        for (const Vec2f &uv : triangle.uv) {
            append_float(uv.x());
            append_float(uv.y());
        }
    }
    for (uint32_t slot : atlas.top_surface_slots)
        append_u32(slot);
    for (float depth : atlas.top_surface_depths)
        append_float(depth);
    bytes.insert(bytes.end(), atlas.bytes.begin(), atlas.bytes.end());
    bytes.insert(bytes.end(), atlas.mask.begin(), atlas.mask.end());
    if (bytes.size() > maximum_bytes) {
        bytes.clear();
        return false;
    }
    return true;
}

bool decode_projected_raw_atlas(const std::vector<uint8_t> &bytes, RawAtlasInput &atlas)
{
    atlas = {};
    constexpr size_t maximum_bytes = size_t(256) * 1024 * 1024;
    if (bytes.size() < 44 || bytes.size() > maximum_bytes ||
        std::memcmp(bytes.data(), "CPRAW001", 8) != 0)
        return false;
    size_t pos = 8;
    auto read_u32 = [&bytes, &pos](uint32_t &value) {
        if (pos > bytes.size() || bytes.size() - pos < 4)
            return false;
        value = uint32_t(bytes[pos]) | (uint32_t(bytes[pos + 1]) << 8) |
                (uint32_t(bytes[pos + 2]) << 16) | (uint32_t(bytes[pos + 3]) << 24);
        pos += 4;
        return true;
    };
    auto read_float = [&read_u32](float &value) {
        uint32_t bits = 0;
        if (!read_u32(bits))
            return false;
        std::memcpy(&value, &bits, sizeof(value));
        return std::isfinite(value);
    };
    uint32_t semantics_count = 0, triangle_count = 0, slot_count = 0;
    uint32_t depth_count = 0, metadata_size = 0, has_mask = 0;
    if (!read_u32(atlas.width) || !read_u32(atlas.height) || !read_u32(atlas.channels) ||
        !read_u32(semantics_count) || !read_u32(triangle_count) ||
        !read_u32(slot_count) || !read_u32(depth_count) ||
        !read_u32(metadata_size) || !read_u32(has_mask) ||
        atlas.width == 0 || atlas.width > 8192 || atlas.height == 0 || atlas.height > 8192 ||
        atlas.channels == 0 || atlas.channels > 4 || semantics_count != atlas.channels ||
        triangle_count == 0 || triangle_count > 10000000 ||
        slot_count > 64 || depth_count > 64 || slot_count != depth_count ||
        metadata_size > 1024 * 1024 || has_mask > 1)
        return false;
    for (uint32_t index = 0; index < semantics_count; ++index) {
        uint32_t length = 0;
        if (!read_u32(length) || length > 4096 || length > bytes.size() - pos)
            return false;
        atlas.channel_semantics.emplace_back(reinterpret_cast<const char *>(bytes.data() + pos), length);
        pos += length;
    }
    if (metadata_size > bytes.size() - pos)
        return false;
    atlas.metadata_json.assign(reinterpret_cast<const char *>(bytes.data() + pos), metadata_size);
    pos += metadata_size;
    if (size_t(triangle_count) > (bytes.size() - pos) / 25u)
        return false;
    atlas.triangle_uvs.resize(triangle_count);
    for (SurfaceTriangleUv &triangle : atlas.triangle_uvs) {
        triangle.valid = bytes[pos++];
        if (triangle.valid > 1)
            return false;
        for (Vec2f &uv : triangle.uv)
            if (!read_float(uv.x()) || !read_float(uv.y()))
                return false;
    }
    atlas.top_surface_slots.resize(slot_count);
    atlas.top_surface_depths.resize(depth_count);
    for (uint32_t &slot : atlas.top_surface_slots)
        if (!read_u32(slot))
            return false;
    for (float &depth : atlas.top_surface_depths)
        if (!read_float(depth))
            return false;
    const size_t pixel_count = size_t(atlas.width) * atlas.height;
    const size_t offset_size = pixel_count * atlas.channels;
    const size_t mask_size = has_mask ? pixel_count : 0;
    if (offset_size > maximum_bytes || mask_size > maximum_bytes - offset_size ||
        bytes.size() - pos != offset_size + mask_size)
        return false;
    atlas.bytes.assign(bytes.begin() + pos, bytes.begin() + pos + offset_size);
    pos += offset_size;
    atlas.mask.assign(bytes.begin() + pos, bytes.end());
    return atlas.valid();
}

} // namespace Slic3r
