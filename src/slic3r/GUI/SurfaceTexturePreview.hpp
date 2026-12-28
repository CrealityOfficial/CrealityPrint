#ifndef slic3r_SurfaceTexturePreview_hpp_
#define slic3r_SurfaceTexturePreview_hpp_

#include "SurfaceColorPreviewColor.hpp"
#include "libslic3r/SurfaceColorData.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace Slic3r {
namespace SurfaceTexturePreviewDetail {

inline double cross(const Vec2d &a, const Vec2d &b)
{
    return a.x() * b.y() - a.y() * b.x();
}

// Interior texels retain their affine local coordinates. The rest of an
// island's rectangle is padding: use the nearest point on its triangle.
inline Vec3d triangle_weights(const Vec2d &point,
                              const std::array<Vec2d, 3> &vertices,
                              double determinant)
{
    const Vec2d delta = point - vertices[0];
    const double b = cross(delta, vertices[2] - vertices[0]) / determinant;
    const double c = cross(vertices[1] - vertices[0], delta) / determinant;
    const Vec3d weights(1.0 - b - c, b, c);
    if (weights.minCoeff() >= 0.0)
        return weights;

    Vec3d nearest = Vec3d::Zero();
    double nearest_distance = std::numeric_limits<double>::infinity();
    for (int edge = 0; edge < 3; ++edge) {
        const int next = (edge + 1) % 3;
        const Vec2d direction = vertices[next] - vertices[edge];
        const double length_sq = direction.squaredNorm();
        const double t = length_sq > 0.0 ?
            std::clamp((point - vertices[edge]).dot(direction) / length_sq, 0.0, 1.0) : 0.0;
        const double distance = (point - vertices[edge] - t * direction).squaredNorm();
        if (distance < nearest_distance) {
            nearest_distance = distance;
            nearest.setZero();
            nearest[edge] = 1.0 - t;
            nearest[next] = t;
        }
    }
    return nearest;
}

inline uint8_t pack_channel(float value)
{
    return uint8_t(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
}

} // namespace SurfaceTexturePreviewDetail

// The sampler is the immutable shared target-color resolver used by slicing.
// Derive disposable opaque targets so GPU interpolation never treats coverage
// as a second blend against whichever model pass happens to be underneath.
using SurfaceTextureTargetSampler =
    std::function<std::optional<SolverColorRGB>(size_t, const Vec3f &)>;
// Generated atlas samples already have precise triangle weights. Preserve them
// through appearance sampling instead of rounding a reconstructed local point.
using SurfaceTextureTargetSamplerBarycentric =
    std::function<std::optional<SolverColorRGB>(size_t, const Vec3d &)>;

// The precise local point is useful for spatial modifier/height-range targets;
// weights still go directly to the appearance resolver without a float round trip.
using SurfaceTextureTargetSamplerWithPosition =
    std::function<std::optional<SolverColorRGB>(size_t, const Vec3d &, const Vec3d &)>;

namespace SurfaceTexturePreviewDetail {
using SurfaceTextureTargetRasterSampler =
    std::function<std::optional<SolverColorRGB>(size_t, const Vec3d &, const Vec3d &)>;

inline size_t target_raster_parallelism(const ImageTextureData &data, size_t requested)
{
    constexpr size_t parallel_pixel_threshold = size_t(256) * 256;
    if (requested <= 1 || data.image.alpha_mode == RgbaRasterAlphaMode::Opaque ||
        data.image.pixels_rgba.size() / 4 < parallel_pixel_threshold)
        return 1;
    return std::min({requested, size_t(4),
        std::max(size_t(1), size_t(std::thread::hardware_concurrency()) / 2)});
}

// Each worker gets its own sampler copy, including mutable value captures.
// Validate ownership before launching tasks, so workers never share output pixels.
// Only the calling thread invokes canceled(); workers observe the atomic stop flag.
inline bool build_surface_texture_target_raster_parallel(
    const ImageTextureData &data,
    const indexed_triangle_set &mesh,
    const SolverColorRGB &base_rgb,
    const SurfaceTextureTargetRasterSampler &sample_target,
    RgbaRaster &output,
    const std::function<bool()> &canceled,
    size_t parallelism)
{
    const auto should_cancel = [&]() { return canceled && canceled(); };
    const int width = int(data.image.width), height = int(data.image.height);
    const size_t pixel_count = data.image.pixels_rgba.size() / 4;
    const double tolerance = std::min(0.01,
        4.0 * double(std::numeric_limits<float>::epsilon()) * std::max(width, height));
    struct Tile { size_t triangle; int min_x, max_x, min_y, max_y; };
    std::vector<Tile> tiles;
    std::vector<uint64_t> handled(pixel_count / 64 + (pixel_count % 64 != 0), 0);
    bool any_mapping = false;
    for (size_t triangle = 0; triangle < mesh.indices.size(); ++triangle) {
        if (should_cancel())
            return false;
        const SurfaceTriangleUv &mapping = data.triangle_uvs[triangle];
        if (!mapping.valid)
            continue;
        any_mapping = true;
        std::array<Vec2d, 3> pixels;
        for (int corner = 0; corner < 3; ++corner) {
            const int index = mesh.indices[triangle][corner];
            if (index < 0 || size_t(index) >= mesh.vertices.size() ||
                !mapping.uv[corner].allFinite() || mapping.uv[corner].minCoeff() < 0.f ||
                mapping.uv[corner].maxCoeff() > 1.f || !mesh.vertices[size_t(index)].allFinite())
                return false;
            pixels[corner] = Vec2d(double(mapping.uv[corner].x()) * width - 0.5,
                                   double(mapping.uv[corner].y()) * height - 0.5);
        }
        if (cross(pixels[1] - pixels[0], pixels[2] - pixels[0]) == 0.0)
            continue;
        const Vec2d minimum = pixels[0].cwiseMin(pixels[1]).cwiseMin(pixels[2]);
        const Vec2d maximum = pixels[0].cwiseMax(pixels[1]).cwiseMax(pixels[2]);
        const int min_x = std::max(0, int(std::lround(minimum.x())));
        const int min_y = std::max(0, int(std::lround(minimum.y())));
        const int max_x = std::min(width - 1, int(std::ceil(maximum.x() - tolerance)));
        const int max_y = std::min(height - 1, int(std::ceil(maximum.y() - tolerance)));
        if (min_x > max_x || min_y > max_y)
            continue;
        for (int y = min_y; y <= max_y; ++y) {
            if (should_cancel())
                return false;
            const int raster_y = data.sampling.uv_origin == SurfaceUvOrigin::BottomLeft ? height - 1 - y : y;
            const size_t begin = size_t(raster_y) * size_t(width) + size_t(min_x);
            const size_t end = size_t(raster_y) * size_t(width) + size_t(max_x) + 1;
            const size_t last_word = (end - 1) / 64;
            for (size_t word = begin / 64; word <= last_word; ++word) {
                const unsigned first_bit = word == begin / 64 ? unsigned(begin % 64) : 0u;
                const unsigned last_bit = word == last_word ? unsigned((end - 1) % 64) + 1u : 64u;
                uint64_t mask = ~uint64_t(0) << first_bit;
                if (last_bit < 64u)
                    mask &= (uint64_t(1) << last_bit) - 1;
                if ((handled[word] & mask) != 0)
                    return false;
                handled[word] |= mask;
            }
        }
        constexpr int tile_rows = 32;
        for (int y = min_y; y <= max_y;) {
            const int end_y = y + std::min(tile_rows - 1, max_y - y);
            tiles.push_back({triangle, min_x, max_x, y, end_y});
            y = end_y + 1;
        }
    }
    if (!any_mapping || should_cancel())
        return false;

    RgbaRaster result = data.image;
    result.alpha_mode = RgbaRasterAlphaMode::Opaque;
    const std::array<uint8_t, 4> background{
        pack_channel(base_rgb[0]), pack_channel(base_rgb[1]), pack_channel(base_rgb[2]), 255 };
    for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
        if ((pixel & 255u) == 0 && should_cancel())
            return false;
        std::copy(background.begin(), background.end(), result.pixels_rgba.begin() + pixel * 4);
    }
    std::atomic<size_t> next_tile {0}, running_workers {0};
    std::atomic<bool> stop {false}, failed {false};
    std::mutex completion_mutex;
    std::condition_variable completed;
    const auto fill_tiles = [&](bool coordinator) {
        try {
            auto local_sample_target = sample_target;
            while (!stop.load(std::memory_order_relaxed)) {
                const size_t tile_index = next_tile.fetch_add(1, std::memory_order_relaxed);
                if (tile_index >= tiles.size())
                    break;
                const Tile &tile = tiles[tile_index];
                const SurfaceTriangleUv &mapping = data.triangle_uvs[tile.triangle];
                std::array<Vec2d, 3> pixels;
                std::array<Vec3d, 3> vertices;
                for (int corner = 0; corner < 3; ++corner) {
                    vertices[corner] = mesh.vertices[size_t(mesh.indices[tile.triangle][corner])].cast<double>();
                    pixels[corner] = Vec2d(double(mapping.uv[corner].x()) * width - 0.5,
                                           double(mapping.uv[corner].y()) * height - 0.5);
                }
                const double determinant = cross(pixels[1] - pixels[0], pixels[2] - pixels[0]);
                for (int y = tile.min_y; y <= tile.max_y; ++y) {
                    const int raster_y = data.sampling.uv_origin == SurfaceUvOrigin::BottomLeft ? height - 1 - y : y;
                    for (int x = tile.min_x; x <= tile.max_x; ++x) {
                        if ((size_t(x - tile.min_x) & 255u) == 0) {
                            if (coordinator && should_cancel())
                                stop.store(true, std::memory_order_relaxed);
                            if (stop.load(std::memory_order_relaxed))
                                return;
                        }
                        const size_t pixel = size_t(raster_y) * size_t(width) + size_t(x);
                        const Vec3d weights = triangle_weights(Vec2d(double(x), double(y)), pixels, determinant);
                        const Vec3d position = weights.x() * vertices[0] + weights.y() * vertices[1] +
                                               weights.z() * vertices[2];
                        const auto target = local_sample_target(tile.triangle, position, weights);
                        if (!target || !std::all_of(target->begin(), target->end(),
                                [](float value) { return std::isfinite(value); })) {
                            failed.store(true, std::memory_order_relaxed);
                            stop.store(true, std::memory_order_relaxed);
                            return;
                        }
                        for (size_t channel = 0; channel < 3; ++channel)
                            result.pixels_rgba[pixel * 4 + channel] = pack_channel((*target)[channel]);
                    }
                }
            }
        } catch (...) {
            failed.store(true, std::memory_order_relaxed);
            stop.store(true, std::memory_order_relaxed);
        }
    };
    std::vector<std::thread> workers;
    parallelism = std::min(parallelism, std::max(size_t(1), tiles.size()));
    workers.reserve(parallelism - 1);
    try {
        for (size_t worker = 1; worker < parallelism; ++worker) {
            running_workers.fetch_add(1, std::memory_order_relaxed);
            try {
                workers.emplace_back([&] {
                    fill_tiles(false);
                    running_workers.fetch_sub(1, std::memory_order_release);
                    completed.notify_one();
                });
            } catch (...) {
                running_workers.fetch_sub(1, std::memory_order_release);
                throw;
            }
        }
        fill_tiles(true);
        while (running_workers.load(std::memory_order_acquire) != 0) {
            std::unique_lock<std::mutex> lock(completion_mutex);
            completed.wait_for(lock, std::chrono::milliseconds(2));
            if (should_cancel())
                stop.store(true, std::memory_order_relaxed);
        }
    } catch (...) {
        failed.store(true, std::memory_order_relaxed);
        stop.store(true, std::memory_order_relaxed);
    }
    for (std::thread &worker : workers)
        worker.join();
    if (failed.load(std::memory_order_relaxed) || stop.load(std::memory_order_relaxed) || should_cancel())
        return false;
    output = std::move(result);
    return true;
}

inline bool build_surface_texture_target_raster_impl(
    const ImageTextureData &data,
    const indexed_triangle_set &mesh,
    const SolverColorRGB &base_rgb,
    const SurfaceTextureTargetRasterSampler &sample_target,
    RgbaRaster &output,
    const std::function<bool()> &canceled = {},
    size_t max_parallelism = 1)
{
    const auto should_cancel = [&]() { return canceled && canceled(); };
    if (&output == &data.image || !data.valid() || !sample_target || should_cancel() ||
        data.triangle_uvs.size() != mesh.indices.size())
        return false;
    if (data.image.alpha_mode == RgbaRasterAlphaMode::Opaque) {
        RgbaRaster result = data.image;
        if (should_cancel())
            return false;
        output = std::move(result);
        return true;
    }
    // Generated projection islands have unique texels and local positions.
    // Shared/imported UVs cannot encode two different painted underlays.
    if (data.uv_map_generator_version != 1 ||
        data.sampling.address_u != SurfaceTextureAddressMode::Clamp ||
        data.sampling.address_v != SurfaceTextureAddressMode::Clamp ||
        data.image.width > uint32_t(std::numeric_limits<int>::max()) ||
        data.image.height > uint32_t(std::numeric_limits<int>::max()))
        return false;
    // Small atlases keep the original scalar path. An explicit opt-in never
    // uses more than half the reported hardware threads, capped at four.
    const size_t parallelism = target_raster_parallelism(data, max_parallelism);
    if (parallelism > 1)
        return build_surface_texture_target_raster_parallel(
            data, mesh, base_rgb, sample_target, output, canceled, parallelism);
    RgbaRaster result = data.image;
    result.alpha_mode = RgbaRasterAlphaMode::Opaque;
    const size_t pixel_count = result.pixels_rgba.size() / 4;
    const std::array<uint8_t, 4> background{
        pack_channel(base_rgb[0]), pack_channel(base_rgb[1]), pack_channel(base_rgb[2]), 255 };
    for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
        if ((pixel & 255u) == 0 && should_cancel())
            return false;
        std::copy(background.begin(), background.end(), result.pixels_rgba.begin() + pixel * 4);
    }
    const int width = int(data.image.width), height = int(data.image.height);
    const double tolerance = std::min(0.01,
        4.0 * double(std::numeric_limits<float>::epsilon()) * std::max(width, height));
    std::vector<uint64_t> handled(pixel_count / 64 + (pixel_count % 64 != 0), 0);
    bool any_mapping = false;
    for (size_t triangle = 0; triangle < mesh.indices.size(); ++triangle) {
        if (should_cancel())
            return false;
        const SurfaceTriangleUv &mapping = data.triangle_uvs[triangle];
        if (!mapping.valid)
            continue;
        any_mapping = true;
        std::array<Vec2d, 3> pixels;
        std::array<Vec3d, 3> vertices;
        for (int corner = 0; corner < 3; ++corner) {
            const int index = mesh.indices[triangle][corner];
            if (index < 0 || size_t(index) >= mesh.vertices.size() ||
                !mapping.uv[corner].allFinite() || mapping.uv[corner].minCoeff() < 0.f ||
                mapping.uv[corner].maxCoeff() > 1.f || !mesh.vertices[size_t(index)].allFinite())
                return false;
            vertices[corner] = mesh.vertices[size_t(index)].cast<double>();
            pixels[corner] = Vec2d(double(mapping.uv[corner].x()) * width - 0.5,
                                   double(mapping.uv[corner].y()) * height - 0.5);
        }
        const double determinant = cross(pixels[1] - pixels[0], pixels[2] - pixels[0]);
        if (determinant == 0.0)
            continue;
        const Vec2d minimum = pixels[0].cwiseMin(pixels[1]).cwiseMin(pixels[2]);
        const Vec2d maximum = pixels[0].cwiseMax(pixels[1]).cwiseMax(pixels[2]);
        const int min_x = std::max(0, int(std::lround(minimum.x())));
        const int min_y = std::max(0, int(std::lround(minimum.y())));
        const int max_x = std::min(width - 1, int(std::ceil(maximum.x() - tolerance)));
        const int max_y = std::min(height - 1, int(std::ceil(maximum.y() - tolerance)));
        for (int y = min_y; y <= max_y; ++y) {
            const int raster_y = data.sampling.uv_origin == SurfaceUvOrigin::BottomLeft ? height - 1 - y : y;
            for (int x = min_x; x <= max_x; ++x) {
                if ((size_t(x - min_x) & 255u) == 0 && should_cancel())
                    return false;
                const size_t pixel = size_t(raster_y) * size_t(width) + size_t(x);
                const uint64_t mask = uint64_t(1) << (pixel % 64);
                if ((handled[pixel / 64] & mask) != 0)
                    return false;
                handled[pixel / 64] |= mask;
                const Vec3d weights = triangle_weights(Vec2d(double(x), double(y)), pixels, determinant);
                const Vec3d position = weights.x() * vertices[0] + weights.y() * vertices[1] +
                                       weights.z() * vertices[2];
                const auto target = sample_target(triangle, position, weights);
                if (!target || !std::all_of(target->begin(), target->end(),
                        [](float value) { return std::isfinite(value); }))
                    return false;
                for (size_t channel = 0; channel < 3; ++channel)
                    result.pixels_rgba[pixel * 4 + channel] = pack_channel((*target)[channel]);
            }
        }
    }
    if (!any_mapping || should_cancel())
        return false;
    output = std::move(result);
    return true;
}
} // namespace SurfaceTexturePreviewDetail

// max_parallelism > 1 opts into a sampler copy per worker for large atlases.
// Mutable value captures are independent; shared captures must be thread safe.
// canceled is always called on the caller thread.
inline bool build_surface_texture_target_raster_with_position(
    const ImageTextureData &data,
    const indexed_triangle_set &mesh,
    const SolverColorRGB &base_rgb,
    const SurfaceTextureTargetSamplerWithPosition &sample_target,
    RgbaRaster &output,
    const std::function<bool()> &canceled = {},
    size_t max_parallelism = 1)
{
    return SurfaceTexturePreviewDetail::build_surface_texture_target_raster_impl(
        data, mesh, base_rgb, sample_target, output, canceled, max_parallelism);
}

inline bool build_surface_texture_target_raster_barycentric(
    const ImageTextureData &data,
    const indexed_triangle_set &mesh,
    const SolverColorRGB &base_rgb,
    const SurfaceTextureTargetSamplerBarycentric &sample_target,
    RgbaRaster &output,
    const std::function<bool()> &canceled = {},
    size_t max_parallelism = 1)
{
    SurfaceTexturePreviewDetail::SurfaceTextureTargetRasterSampler sampler;
    if (sample_target) {
        if (SurfaceTexturePreviewDetail::target_raster_parallelism(data, max_parallelism) > 1)
            sampler = [sample_target](size_t triangle, const Vec3d &, const Vec3d &weights) {
                return sample_target(triangle, weights);
            };
        else
            sampler = [&sample_target](size_t triangle, const Vec3d &, const Vec3d &weights) {
                return sample_target(triangle, weights);
            };
    }
    return SurfaceTexturePreviewDetail::build_surface_texture_target_raster_impl(
        data, mesh, base_rgb, sampler, output, canceled, max_parallelism);
}

// Compatibility entry point for existing callers that sample float positions.
inline bool build_surface_texture_target_raster(
    const ImageTextureData &data,
    const indexed_triangle_set &mesh,
    const SolverColorRGB &base_rgb,
    const SurfaceTextureTargetSampler &sample_target,
    RgbaRaster &output,
    const std::function<bool()> &canceled = {},
    size_t max_parallelism = 1)
{
    SurfaceTexturePreviewDetail::SurfaceTextureTargetRasterSampler sampler;
    if (sample_target) {
        if (SurfaceTexturePreviewDetail::target_raster_parallelism(data, max_parallelism) > 1)
            sampler = [sample_target](size_t triangle, const Vec3d &point, const Vec3d &) {
                return sample_target(triangle, point.cast<float>());
            };
        else
            sampler = [&sample_target](size_t triangle, const Vec3d &point, const Vec3d &) {
                return sample_target(triangle, point.cast<float>());
            };
    }
    return SurfaceTexturePreviewDetail::build_surface_texture_target_raster_impl(
        data, mesh, base_rgb, sampler, output, canceled, max_parallelism);
}
// Build only CPU data. The source remains the target-color image used by
// slicing, while the caller uploads this disposable raster on the GL thread.
// Failure/cancellation leaves output untouched, including unsupported dither
// UV layouts (a shared/repeated texel cannot encode two local Bayer phases).
inline bool build_surface_texture_preview_raster(
    const ImageTextureData &data,
    const indexed_triangle_set &mesh,
    const SurfaceColorPreviewSpecification &specification,
    RgbaRaster &output,
    const std::function<bool()> &canceled = {})
{
    using namespace SurfaceTexturePreviewDetail;
    const auto should_cancel = [&]() { return canceled && canceled(); };
    if (&output == &data.image || should_cancel() || !data.image.valid())
        return false;

    RgbaRaster result = data.image;
    if (!specification.simulate_result_colors) {
        if (should_cancel())
            return false;
        output = std::move(result);
        return true;
    }

    SurfaceColorPreviewColorEvaluator evaluator(specification);
    const bool straight_alpha = data.image.alpha_mode == RgbaRasterAlphaMode::Straight;
    const size_t pixel_count = data.image.pixels_rgba.size() / 4;

    // A single available material is independent of target RGB, calibration,
    // old atlas channels and dither coordinates. Keep source coverage intact.
    if (specification.component_colors.size() == 1) {
        const auto color = evaluator.color(ColorRGBA(0.f, 0.f, 0.f, 1.f), Vec3f::Zero());
        if (!color)
            return false;
        const std::array<uint8_t, 3> rgb { pack_channel(color->r()), pack_channel(color->g()),
                                           pack_channel(color->b()) };
        for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
            if ((pixel & 255u) == 0 && should_cancel())
                return false;
            const size_t offset = pixel * 4;
            if (!straight_alpha || result.pixels_rgba[offset + 3] != 0)
                std::copy(rgb.begin(), rgb.end(), result.pixels_rgba.begin() + offset);
        }
        if (should_cancel())
            return false;
        output = std::move(result);
        return true;
    }

    // Match ImageMap's simulated-texture cache: reduce each RGB channel to
    // five bits and predict the center of each occupied bin once. A photograph
    // then needs at most 32^3 solves instead of millions of distinct solves.
    // This approximation belongs only to the disposable SCREEN PREVIEW, never
    // to slicing. Keep the original atlas dimensions/UVs and per-pixel alpha.
    // Small images and spatial dithering retain the exact per-pixel evaluator.
    constexpr size_t exact_pixel_limit = 65536;
    constexpr unsigned cache_channel_bits = 5;
    constexpr unsigned cache_channel_shift = 8 - cache_channel_bits;
    constexpr unsigned bin_center = 1u << (cache_channel_shift - 1);
    constexpr size_t cache_size = size_t(1) << (3 * cache_channel_bits);
    const bool use_quantized_cache = pixel_count > exact_pixel_limit &&
        !specification.solver_options.dithering_enabled;
    struct CachedPreviewRgb { std::array<uint8_t, 3> rgb {}; bool valid { false }; };
    std::vector<CachedPreviewRgb> quantized_cache(use_quantized_cache ? cache_size : 0);
    const auto quantized_color = [&](const uint8_t *source) -> const std::array<uint8_t, 3> * {
        const unsigned r = unsigned(source[0]) >> cache_channel_shift;
        const unsigned g = unsigned(source[1]) >> cache_channel_shift;
        const unsigned b = unsigned(source[2]) >> cache_channel_shift;
        const size_t key = size_t(r) | (size_t(g) << cache_channel_bits) |
                           (size_t(b) << (2 * cache_channel_bits));
        CachedPreviewRgb &entry = quantized_cache[key];
        if (!entry.valid) {
            // Also check between expensive queries, not just between pixels.
            if (should_cancel())
                return nullptr;
            const ColorRGBA target(float((r << cache_channel_shift) + bin_center) / 255.0f,
                                   float((g << cache_channel_shift) + bin_center) / 255.0f,
                                   float((b << cache_channel_shift) + bin_center) / 255.0f, 1.0f);
            auto predicted = evaluator.color(target, Vec3f::Zero());
            if (!predicted || !std::isfinite(predicted->r()) ||
                !std::isfinite(predicted->g()) || !std::isfinite(predicted->b()))
                return nullptr;
            entry.rgb = { pack_channel(predicted->r()), pack_channel(predicted->g()),
                          pack_channel(predicted->b()) };
            entry.valid = true;
        }
        return &entry.rgb;
    };
    const auto predict_pixel = [&](size_t pixel, const Vec3f &local_position) {
        const size_t offset = pixel * 4;
        const uint8_t *source = data.image.pixels_rgba.data() + offset;
        if (straight_alpha && source[3] == 0)
            return true;
        // Both the stored targets and evaluator results are display RGB.
        // Alpha is coverage, not a second blend against the model background.
        if (use_quantized_cache) {
            const auto *rgb = quantized_color(source);
            if (rgb == nullptr)
                return false;
            // Pack once per color bucket, not three times per atlas pixel.
            std::copy(rgb->begin(), rgb->end(), result.pixels_rgba.begin() + offset);
            return true;
        }
        const ColorRGBA target(float(source[0]) / 255.0f,
                               float(source[1]) / 255.0f,
                               float(source[2]) / 255.0f,
                               straight_alpha ? float(source[3]) / 255.0f : 1.0f);
        const auto predicted = evaluator.color(target, local_position);
        if (!predicted || !std::isfinite(predicted->r()) ||
            !std::isfinite(predicted->g()) || !std::isfinite(predicted->b()))
            return false;
        result.pixels_rgba[offset] = pack_channel(predicted->r());
        result.pixels_rgba[offset + 1] = pack_channel(predicted->g());
        result.pixels_rgba[offset + 2] = pack_channel(predicted->b());
        // Leave the alpha byte and alpha mode exactly as supplied.
        return true;
    };

    std::vector<uint64_t> handled;
    if (specification.solver_options.dithering_enabled) {
        // ImageProjectionCore's version 1 packs each triangle into its own
        // axis-aligned rectangle, with the minimum UV at a texel center.
        // Imported/repeated/overlapping UVs need a geometry-aware shader or
        // repacking; guessing their local position would give wrong colors.
        constexpr int32_t generated_atlas_uv_version = 1;
        if (data.uv_map_generator_version != generated_atlas_uv_version ||
            data.sampling.address_u != SurfaceTextureAddressMode::Clamp ||
            data.sampling.address_v != SurfaceTextureAddressMode::Clamp ||
            (data.sampling.uv_origin != SurfaceUvOrigin::BottomLeft &&
             data.sampling.uv_origin != SurfaceUvOrigin::TopLeft) ||
            data.triangle_uvs.size() != mesh.indices.size() ||
            data.image.width > uint32_t(std::numeric_limits<int>::max()) ||
            data.image.height > uint32_t(std::numeric_limits<int>::max()))
            return false;

        // One bit per pixel (2 MiB for a 4096-square atlas), also detects
        // overlapping island rectangles without an owner/distance raster.
        handled.assign(pixel_count / 64 + (pixel_count % 64 != 0), 0);
        const int width = int(data.image.width);
        const int height = int(data.image.height);
        const double tolerance = std::min(0.01,
            4.0 * double(std::numeric_limits<float>::epsilon()) * std::max(width, height));
        bool any_valid_uv = false;
        for (size_t triangle_index = 0; triangle_index < mesh.indices.size(); ++triangle_index) {
            if (should_cancel())
                return false;
            const SurfaceTriangleUv &mapping = data.triangle_uvs[triangle_index];
            if (!mapping.finite())
                return false;
            if (!mapping.valid)
                continue;
            any_valid_uv = true;
            std::array<Vec2d, 3> pixels;
            std::array<Vec3d, 3> vertices;
            for (int corner = 0; corner < 3; ++corner) {
                const int index = mesh.indices[triangle_index][corner];
                if (index < 0 || size_t(index) >= mesh.vertices.size() ||
                    !mesh.vertices[size_t(index)].allFinite() ||
                    mapping.uv[corner].minCoeff() < 0.0f ||
                    mapping.uv[corner].maxCoeff() > 1.0f)
                    return false;
                vertices[corner] = mesh.vertices[size_t(index)].cast<double>();
                pixels[corner] = Vec2d(double(mapping.uv[corner].x()) * width - 0.5,
                                       double(mapping.uv[corner].y()) * height - 0.5);
            }
            const double determinant = cross(pixels[1] - pixels[0], pixels[2] - pixels[0]);
            // Collapsed triangles have no visible area. Their otherwise
            // unused texels still receive the zero-position prediction below.
            if (determinant == 0.0)
                continue;

            const Vec2d minimum = pixels[0].cwiseMin(pixels[1]).cwiseMin(pixels[2]);
            const Vec2d maximum = pixels[0].cwiseMax(pixels[1]).cwiseMax(pixels[2]);
            const double start_x = std::round(minimum.x());
            const double start_y = std::round(minimum.y());
            if (std::abs(minimum.x() - start_x) > tolerance ||
                std::abs(minimum.y() - start_y) > tolerance ||
                start_x < 0.0 || start_y < 0.0 ||
                maximum.x() > double(width - 1) + tolerance ||
                maximum.y() > double(height - 1) + tolerance)
                return false;
            const int min_x = int(start_x);
            const int min_y = int(start_y);
            const int max_x = std::min(width - 1, int(std::ceil(maximum.x() - tolerance)));
            const int max_y = std::min(height - 1, int(std::ceil(maximum.y() - tolerance)));

            // This includes all texels touched by bilinear sampling of the
            // island, including texel centers just outside its triangle.
            // Do not downsample: neighboring atlas islands must stay separate.
            for (int y = min_y; y <= max_y; ++y) {
                if (should_cancel())
                    return false;
                const int raster_y = data.sampling.uv_origin == SurfaceUvOrigin::BottomLeft ?
                    height - 1 - y : y;
                for (int x = min_x; x <= max_x; ++x) {
                    const size_t pixel = size_t(raster_y) * size_t(width) + size_t(x);
                    if ((size_t(x - min_x) & 255u) == 0 && should_cancel())
                        return false;
                    const uint64_t mask = uint64_t(1) << (pixel % 64);
                    uint64_t &word = handled[pixel / 64];
                    if ((word & mask) != 0)
                        return false;
                    word |= mask;
                    const Vec3d weights = triangle_weights(Vec2d(double(x), double(y)), pixels, determinant);
                    const Vec3f local_position = (weights.x() * vertices[0] +
                        weights.y() * vertices[1] + weights.z() * vertices[2]).cast<float>();
                    if (!local_position.allFinite() || !predict_pixel(pixel, local_position))
                        return false;
                }
            }
        }
        if (!any_valid_uv)
            return false;
    }

    // Non-dither colors need one linear pass. For dither, visit only the
    // unmapped pixels here so no original-color seams remain at island edges.
    for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
        if ((pixel & 255u) == 0 && should_cancel())
            return false;
        if (!handled.empty() && (handled[pixel / 64] & (uint64_t(1) << (pixel % 64))) != 0)
            continue;
        if (!predict_pixel(pixel, Vec3f::Zero()))
            return false;
    }
    if (should_cancel())
        return false;
    output = std::move(result);
    return true;
}

inline bool build_raw_atlas_preview_raster(
    const RawAtlasInput &raw,
    const ImageTextureData &source,
    const SurfaceColorPreviewSpecification &specification,
    RgbaRaster &output,
    const std::function<bool()> &canceled = {})
{
    using namespace SurfaceTexturePreviewDetail;
    const auto should_cancel = [&]() { return canceled && canceled(); };
    if (&output == &source.image || should_cancel() || !raw.valid() ||
        !source.image.valid() || raw.width != source.image.width ||
        raw.height != source.image.height || raw.channels < 1 || raw.channels > 4)
        return false;

    // Existing multi-channel control images no longer define a mixture when
    // only one physical component remains. Do not reinterpret their channels.
    if (specification.ready && specification.simulate_result_colors &&
        specification.component_colors.size() == 1)
        return build_surface_texture_preview_raster(source, indexed_triangle_set{},
                                                    specification, output, canceled);

    RgbaRaster result = source.image;
    if (!specification.simulate_result_colors) {
        if (should_cancel())
            return false;
        output = std::move(result);
        return true;
    }
    if (!specification.ready || specification.component_colors.size() != raw.channels)
        return false;

    SurfaceColorPreviewColorEvaluator evaluator(specification);
    // Slice sampling interpolates controls before mixing; interpolation of
    // these predicted texels at patch boundaries is only a display estimate.
    const size_t pixel_count = size_t(raw.width) * size_t(raw.height);
    for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
        if ((pixel & 255u) == 0 && should_cancel())
            return false;
        const size_t target = pixel * 4;
        if (result.pixels_rgba[target + 3] == 0)
            continue;
        const auto predicted = evaluator.color_raw(raw.bytes.data() + pixel * raw.channels,
                                                   raw.channels);
        if (!predicted)
            return false;
        result.pixels_rgba[target] = pack_channel(predicted->r());
        result.pixels_rgba[target + 1] = pack_channel(predicted->g());
        result.pixels_rgba[target + 2] = pack_channel(predicted->b());
    }
    if (should_cancel())
        return false;
    output = std::move(result);
    return true;
}

} // namespace Slic3r

#endif // slic3r_SurfaceTexturePreview_hpp_
