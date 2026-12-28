#include <catch2/catch.hpp>

#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/ImageProjectionCore.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/TextureMappingTargetColor.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/SurfaceTexturePreview.hpp"
#include "slic3r/GUI/SurfaceColorPreviewConfig.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include <atomic>
#include <mutex>
#include <set>
#include <thread>
#include <stdexcept>

using namespace Slic3r;

namespace {
indexed_triangle_set target_preview_mesh()
{
    indexed_triangle_set mesh;
    mesh.vertices = { Vec3f(0.f, 0.f, 0.f), Vec3f(1.f, 0.f, 0.f), Vec3f(0.f, 1.f, 0.f) };
    mesh.indices = { Vec3i32(0, 1, 2) };
    return mesh;
}

ImageTextureData target_preview_image()
{
    ImageTextureData data;
    data.image.width = data.image.height = 2;
    data.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    data.image.pixels_rgba = { 255, 0, 0, 255, 255, 0, 0, 128,
                              255, 0, 0, 0, 255, 0, 0, 0 };
    SurfaceTriangleUv uv;
    uv.valid = 1;
    uv.uv = { Vec2f(.25f, .25f), Vec2f(.75f, .25f), Vec2f(.25f, .75f) };
    data.triangle_uvs = { uv };
    data.sampling.uv_origin = SurfaceUvOrigin::TopLeft;
    data.uv_map_generator_version = 1;
    return data;
}
}

TEST_CASE("Surface texture target preview samples the immutable appearance resolver", "[texture_mapping][preview]")
{
    const auto mesh = target_preview_mesh();
    const auto source = target_preview_image();
    const auto original = source;
    const SolverColorRGB blue{{ 0.f, 0.f, 1.f }};
    RgbaRaster first;
    // The resolver may supply painted targets that cannot be recovered from
    // the image's RGB bytes. Positions are local mesh coordinates.
    const SurfaceTextureTargetSampler painted = [](size_t triangle, const Vec3f &point) {
        REQUIRE(triangle == 0);
        return std::optional<SolverColorRGB>({{ point.x(), point.y(), 0.25f }});
    };
    REQUIRE(build_surface_texture_target_raster(source, mesh, blue, painted, first));
    REQUIRE(first.alpha_mode == RgbaRasterAlphaMode::Opaque);
    REQUIRE(first.pixels_rgba[0] == 0);
    REQUIRE(first.pixels_rgba[1] == 0);
    REQUIRE(first.pixels_rgba[4] == 255);
    REQUIRE(first.pixels_rgba[9] == 255);
    // Rectangle padding uses a point on the triangle, not a point outside it.
    REQUIRE(first.pixels_rgba[12] == 128);
    REQUIRE(first.pixels_rgba[13] == 128);
    for (size_t alpha = 3; alpha < first.pixels_rgba.size(); alpha += 4)
        REQUIRE(first.pixels_rgba[alpha] == 255);
    REQUIRE(source == original);

    RgbaRaster second;
    const SurfaceTextureTargetSampler changed_base = [](size_t, const Vec3f &) {
        return std::optional<SolverColorRGB>({{ 0.f, 1.f, 0.f }});
    };
    REQUIRE(build_surface_texture_target_raster(source, mesh, blue, changed_base, second));
    REQUIRE(second.pixels_rgba != first.pixels_rgba);
    REQUIRE(source == original);
}

TEST_CASE("Legacy opaque surface targets remain baked", "[texture_mapping][preview]")
{
    auto source = target_preview_image();
    source.image.alpha_mode = RgbaRasterAlphaMode::Opaque;
    source.uv_map_generator_version = 0;
    bool sampled = false;
    const SurfaceTextureTargetSampler unexpected = [&sampled](size_t, const Vec3f &) {
        sampled = true;
        return std::optional<SolverColorRGB>({{ 0.f, 1.f, 0.f }});
    };
    RgbaRaster output;
    REQUIRE(build_surface_texture_target_raster(source, target_preview_mesh(), {{ 0.f, 0.f, 1.f }}, unexpected, output));
    REQUIRE(output == source.image);
    REQUIRE_FALSE(sampled);
}

TEST_CASE("Canceled or ambiguous surface target previews leave the previous result intact", "[texture_mapping][preview]")
{
    const auto source = target_preview_image();
    auto mesh = target_preview_mesh();
    RgbaRaster output = source.image;
    const auto previous = output;
    const SurfaceTextureTargetSampler target = [](size_t, const Vec3f &) {
        return std::optional<SolverColorRGB>({{ 0.f, 1.f, 0.f }});
    };
    REQUIRE_FALSE(build_surface_texture_target_raster(source, mesh, {{ 0.f, 0.f, 1.f }}, target, output, [] { return true; }));
    REQUIRE(output == previous);
    auto overlapping = source;
    overlapping.triangle_uvs.push_back(overlapping.triangle_uvs.front());
    mesh.indices.push_back(mesh.indices.front());
    REQUIRE_FALSE(build_surface_texture_target_raster(overlapping, mesh, {{ 0.f, 0.f, 1.f }}, target, output));
    REQUIRE(output == previous);
}
TEST_CASE("Projected skinny-triangle targets preserve barycentric precision through both preview modes", "[texture_mapping][preview][precision]")
{
    const bool painted = GENERATE(false, true);
    const bool simulate = GENERATE(false, true);
    CAPTURE(painted, simulate);
    // Actual float mesh and UV coordinates of projected cat triangle 1770.
    indexed_triangle_set mesh;
    mesh.vertices = {
        Vec3f(5.7683253288269043f, -9.3320789337158203f, 5.3035922050476074f),
        Vec3f(5.7240643501281738f, -9.3904342651367188f, 5.262333869934082f),
        Vec3f(5.9084858894348145f, -9.1455221176147461f, 5.4218087196350098f)
    };
    mesh.indices = {Vec3i32(0, 1, 2)};
    SurfaceTriangleUv uv;
    uv.valid = 1;
    uv.uv = {
        Vec2f(0.14066193997859955f, 0.99895578622817993f),
        Vec2f(0.1390380859375f, 0.9989013671875f),
        Vec2f(0.14571742713451385f, 0.9989013671875f)
    };
    ImageTextureData source;
    // Keep the real UVs and 4096-wide texel coordinate. A short raster avoids
    // allocating a full 4096^2 atlas; its padding still projects texel 570 onto
    // the same horizontal BC edge and reproduces the logged exact weights.
    source.image.width = 4096;
    source.image.height = 8;
    source.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    source.image.pixels_rgba.resize(4096 * 8 * 4, 0);
    source.image.pixels_rgba[570 * 4] = 255;
    source.image.pixels_rgba[570 * 4 + 3] = 128;
    source.triangle_uvs = {uv};
    source.uv_map_generator_version = 1;
    source.sampling.filter = SurfaceTextureFilterMode::Nearest;
    source.sampling.uv_origin = SurfaceUvOrigin::BottomLeft;
    const ImageTextureData original_source = source;

    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 3);
    // Preserve the real float vertices used by the failed Prepare preview.
    ModelVolume *volume = object->add_volume(TriangleMesh(mesh),
        ModelVolumeType::MODEL_PART, false, false);
    if (painted) volume->mmu_segmentation_facets.set_triangle_from_string(0, "08483");
    const auto paint_timestamp = volume->mmu_segmentation_facets.timestamp();
    REQUIRE(volume->surface_color_data.replace_image_texture(source, volume->mesh().its));
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#FF0000", "#0000FF", "#00FF00"};
    TextureMappingTargetColorResolver resolver(*object, *volume, mixed, colors);
    REQUIRE(resolver.valid());
    REQUIRE(resolver.base_rgb());
    bool observed_exact_edge = false;
    size_t sample_count = 0;
    const SurfaceTextureTargetSamplerBarycentric target =
        [&](size_t triangle, const Vec3d &weights) -> std::optional<SolverColorRGB> {
            ++sample_count;
            if (weights[0] == 0.0 &&
                std::abs(weights[1] - 0.96344839740944088) < 1e-12 &&
                std::abs(weights[2] - 0.036551602590559139) < 1e-12)
                observed_exact_edge = true;
            const auto color = resolver.sample_barycentric(triangle, weights);
            return color.outcome == TextureMappingSampleOutcome::Hit ?
                std::optional<SolverColorRGB>(color.rgb) : std::nullopt;
        };
    RgbaRaster targets;
    REQUIRE(build_surface_texture_target_raster_barycentric(
        source, mesh, *resolver.base_rgb(), target, targets));
    CHECK(sample_count > 0);
    CHECK(observed_exact_edge);
    REQUIRE(targets.alpha_mode == RgbaRasterAlphaMode::Opaque);
    const size_t offset = 570 * 4;
    CHECK(targets.pixels_rgba[offset] == 128);
    CHECK(targets.pixels_rgba[offset + 1] == (painted ? 0 : 127));
    CHECK(targets.pixels_rgba[offset + 2] == (painted ? 127 : 0));
    CHECK(targets.pixels_rgba[offset + 3] == 255);

    ImageTextureData derived = source;
    derived.image = targets;
    const ImageTextureData unchanged_derived = derived;
    SurfaceColorPreviewSpecification specification;
    specification.ready = true;
    specification.simulate_result_colors = simulate;
    specification.simulation_parameters_valid = true;
    specification.component_colors = {{{1.f, 0.f, 0.f}}, {{0.f, 0.f, 1.f}}, {{0.f, 1.f, 0.f}}};
    specification.sidewall_options.modulation_mode = TextureMappingModulationMode::LineWidth;
    specification.base_outer_width_mm = 0.95;
    specification.maximum_outer_width_mm = 0.95;
    specification.minimum_outer_width_mm = 0.32;
    specification.layer_height_mm = 0.08;
    specification.global_strength = 1.0;
    RgbaRaster rendered;
    REQUIRE(build_surface_texture_preview_raster(derived, mesh, specification, rendered));
    CHECK(rendered.width == targets.width);
    CHECK(rendered.height == targets.height);
    CHECK(rendered.alpha_mode == RgbaRasterAlphaMode::Opaque);
    if (!simulate) {
        CHECK(rendered == targets);
    } else {
        SurfaceColorPreviewColorEvaluator evaluator(specification);
        const ColorRGBA appearance(float(targets.pixels_rgba[offset]) / 255.f,
            float(targets.pixels_rgba[offset + 1]) / 255.f,
            float(targets.pixels_rgba[offset + 2]) / 255.f, 1.f);
        const auto expected = evaluator.color(appearance, Vec3f::Zero());
        REQUIRE(expected);
        CHECK(float(rendered.pixels_rgba[offset]) / 255.f == Approx(expected->r()).margin(1.f / 255.f));
        CHECK(float(rendered.pixels_rgba[offset + 1]) / 255.f == Approx(expected->g()).margin(1.f / 255.f));
        CHECK(float(rendered.pixels_rgba[offset + 2]) / 255.f == Approx(expected->b()).margin(1.f / 255.f));
    }
    CHECK(source == original_source);
    CHECK(derived == unchanged_derived);
    REQUIRE(volume->surface_color_data.image_texture());
    CHECK(*volume->surface_color_data.image_texture() == original_source);
    CHECK(volume->mmu_segmentation_facets.timestamp() == paint_timestamp);
}

TEST_CASE("Single-component preview uses its physical color without solver or dither calibration",
          "[texture_mapping][preview][single-component]")
{
    SurfaceColorPreviewSpecification spec;
    spec.ready = true;
    spec.simulate_result_colors = true;
    spec.component_colors = {{{.2f, .4f, .6f}}};
    spec.solver_options.dithering_enabled = true;
    spec.sidewall_options.minimum_visibility_enabled = true;
    spec.sidewall_options.minimum_visibility_pct = 100.f;
    spec.sidewall_options.component_strength_pct = {0.f};
    SurfaceColorPreviewColorEvaluator evaluator(spec);
    const ColorRGBA target(1.f, 0.f, 0.f, .25f);
    const auto predicted = evaluator.color(target, Vec3f::Constant(std::numeric_limits<float>::quiet_NaN()));
    REQUIRE(predicted);
    CHECK(predicted->r() == Approx(.2f));
    CHECK(predicted->g() == Approx(.4f));
    CHECK(predicted->b() == Approx(.6f));
    CHECK(predicted->a() == 1.f);
    const uint8_t old_controls[4] = {0, 255, 128, 17};
    REQUIRE(evaluator.color_raw(old_controls, 4));
    CHECK_FALSE(evaluator.color_raw(nullptr, 4));
    spec.simulate_result_colors = false;
    SurfaceColorPreviewColorEvaluator original(spec);
    const auto unchanged = original.color(target, Vec3f::Zero());
    REQUIRE(unchanged);
    CHECK(unchanged->r() == target.r());
    CHECK(unchanged->a() == target.a());
    spec.simulate_result_colors = true;
    spec.component_colors[0][0] = std::numeric_limits<float>::quiet_NaN();
    SurfaceColorPreviewColorEvaluator invalid(spec);
    CHECK_FALSE(invalid.color(target, Vec3f::Zero()));
}

TEST_CASE("Single-component texture result preserves coverage, source data and cancellation",
          "[texture_mapping][preview][single-component]")
{
    ImageTextureData source = target_preview_image();
    source.uv_map_generator_version = 0;
    source.sampling.address_u = SurfaceTextureAddressMode::Repeat;
    const auto unchanged = source;
    SurfaceColorPreviewSpecification spec;
    spec.ready = true;
    spec.simulate_result_colors = true;
    spec.component_colors = {{{.2f, .4f, .6f}}};
    spec.solver_options.dithering_enabled = true;
    RgbaRaster output;
    REQUIRE(build_surface_texture_preview_raster(source, target_preview_mesh(), spec, output));
    CHECK(output.alpha_mode == source.image.alpha_mode);
    CHECK(output.width == source.image.width);
    CHECK(output.height == source.image.height);
    for (size_t pixel = 0; pixel < 4; ++pixel) {
        const size_t offset = pixel * 4;
        CHECK(output.pixels_rgba[offset + 3] == source.image.pixels_rgba[offset + 3]);
        if (source.image.pixels_rgba[offset + 3] != 0) {
            CHECK(output.pixels_rgba[offset] == 51);
            CHECK(output.pixels_rgba[offset + 1] == 102);
            CHECK(output.pixels_rgba[offset + 2] == 153);
        }
    }
    CHECK(source == unchanged);
    spec.simulate_result_colors = false;
    REQUIRE(build_surface_texture_preview_raster(source, target_preview_mesh(), spec, output));
    CHECK(output == source.image);
    spec.simulate_result_colors = true;
    CHECK_FALSE(build_surface_texture_preview_raster(source, target_preview_mesh(), spec, output,
                                                    [] { return true; }));
    CHECK(output == source.image);
}

TEST_CASE("Single-component result ignores obsolete multi-channel atlas controls",
          "[texture_mapping][preview][single-component][atlas]")
{
    const auto source = target_preview_image();
    RawAtlasInput raw;
    raw.width = source.image.width;
    raw.height = source.image.height;
    raw.channels = 4;
    raw.bytes.assign(16, 255);
    raw.mask = {255, 128, 0, 0};
    raw.channel_semantics = {"C", "M", "Y", "W"};
    raw.triangle_uvs = source.triangle_uvs;
    REQUIRE(raw.valid());
    SurfaceColorPreviewSpecification spec;
    spec.ready = true;
    spec.simulate_result_colors = true;
    spec.component_colors = {{{.2f, .4f, .6f}}};
    spec.solver_options.dithering_enabled = true;
    RgbaRaster first;
    REQUIRE(build_raw_atlas_preview_raster(raw, source, spec, first));
    CHECK(first.pixels_rgba[0] == 51);
    CHECK(first.pixels_rgba[1] == 102);
    CHECK(first.pixels_rgba[2] == 153);
    CHECK(first.pixels_rgba[7] == 128);
    CHECK(first.pixels_rgba[11] == 0);
    raw.bytes.assign(16, 0);
    RgbaRaster second;
    REQUIRE(build_raw_atlas_preview_raster(raw, source, spec, second));
    CHECK(second == first);
    spec.simulate_result_colors = false;
    REQUIRE(build_raw_atlas_preview_raster(raw, source, spec, second));
    CHECK(second == source.image);
    spec.simulate_result_colors = true;
    raw.bytes.pop_back();
    CHECK_FALSE(build_raw_atlas_preview_raster(raw, source, spec, second));
    CHECK(second == source.image);
}

namespace {
ImageTextureData regional_preview_targets(const ImageTextureData &layout,
    const indexed_triangle_set &mesh, const TextureMappingRegionBaseSnapshot &regions,
    const TextureMappingTargetColorResolver &targets)
{
    ImageTextureData result = layout;
    const auto base = regions.base_rgb();
    REQUIRE(base);
    const SurfaceTextureTargetSamplerWithPosition callback =
        [&](size_t triangle, const Vec3d &point, const Vec3d &weights) -> std::optional<SolverColorRGB> {
            const auto sample = targets.sample_barycentric(triangle, weights, regions);
            return sample.outcome == TextureMappingSampleOutcome::Hit && sample.raw_channels == 0 ?
                std::optional<SolverColorRGB>(sample.rgb) : std::nullopt;
        };
    REQUIRE(build_surface_texture_target_raster_with_position(layout, mesh, *base,
        callback, result.image));
    return result;
}
void require_regional_preview_rgb(const ImageTextureData &texture,
    const indexed_triangle_set &mesh, size_t triangle, const Vec3d &weights,
    const SolverColorRGB &expected)
{
    SurfaceColorData data;
    REQUIRE(data.replace_image_texture(texture, mesh));
    SurfaceColorSourceResolver resolver(data, mesh);
    const auto sample = resolver.sample_rgb_barycentric(triangle, weights);
    REQUIRE(sample.has_color());
    for (size_t channel = 0; channel < 3; ++channel)
        CHECK(sample.rgb[int(channel)] == Approx(expected[channel]).margin(0.01));
    CHECK(sample.alpha == Approx(1.f));
}
}

TEST_CASE("Private regional target atlases resolve a modifier inside a large source face",
          "[texture_mapping][preview][region-colors]")
{
    const auto mesh = target_preview_mesh();
    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 1);
    object->add_instance();
    ModelVolume *volume = object->add_volume(TriangleMesh(mesh), ModelVolumeType::MODEL_PART, false, false);
    ModelVolume *modifier = object->add_volume(make_cube(.2, 2., 2.), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    modifier->set_offset(Vec3d(.4, -.1, -1.));
    modifier->config.set("extruder", 2);
    const auto source_timestamp = volume->surface_color_data.timestamp();
    MixedFilamentManager mixed;
    const std::vector<std::string> palette {"#0000FF", "#FF0000"};
    TextureMappingRegionBaseSnapshot regions(*object, *volume, mixed, palette);
    TextureMappingTargetColorResolver targets(*object, *volume, mixed, palette);
    REQUIRE(regions.valid()); REQUIRE(regions.has_overrides()); REQUIRE(targets.valid());
    MeshTextureAtlasLayoutParameters options;
    options.atlas_size = 64; options.atlas_pixel_budget = 64 * 64;
    const auto layout = build_mesh_texture_atlas_layout(mesh, options);
    REQUIRE(layout.succeeded());
    const auto output = regional_preview_targets(layout.texture, mesh, regions, targets);
    // All three source vertices lie outside the modifier; vertex colors or a
    // single face color would completely miss this narrow interior red band.
    require_regional_preview_rgb(output, mesh, 0, Vec3d(.4, .5, .1), {{1.f, 0.f, 0.f}});
    require_regional_preview_rgb(output, mesh, 0, Vec3d(.8, .1, .1), {{0.f, 0.f, 1.f}});
    require_regional_preview_rgb(output, mesh, 0, Vec3d(.1, .8, .1), {{0.f, 0.f, 1.f}});
    CHECK(volume->surface_color_data.timestamp() == source_timestamp);
    CHECK_FALSE(volume->surface_color_data.has_active_source());
}

TEST_CASE("Private regional target atlases separate shared UVs and cover missing image UVs",
          "[texture_mapping][preview][region-colors][alpha]")
{
    const int alpha = GENERATE(0, 128, 255);
    const bool missing_second_uv = GENERATE(false, true);
    CAPTURE(alpha, missing_second_uv);
    auto mesh = target_preview_mesh();
    mesh.vertices.insert(mesh.vertices.end(), {Vec3f(2, 0, 0), Vec3f(3, 0, 0), Vec3f(2, 1, 0)});
    mesh.indices.push_back(Vec3i32(3, 4, 5));
    auto source = target_preview_image();
    for (size_t i = 0; i < source.image.pixels_rgba.size(); i += 4) {
        source.image.pixels_rgba[i] = 0; source.image.pixels_rgba[i + 1] = 255;
        source.image.pixels_rgba[i + 2] = 0; source.image.pixels_rgba[i + 3] = uint8_t(alpha);
    }
    source.triangle_uvs.push_back(source.triangle_uvs.front());
    source.triangle_uvs.back().valid = missing_second_uv ? 0 : 1;
    const auto original = source;
    Model model; ModelObject *object = model.add_object(); object->config.set("extruder", 1);
    object->add_instance();
    ModelVolume *volume = object->add_volume(TriangleMesh(mesh), ModelVolumeType::MODEL_PART, false, false);
    REQUIRE(volume->surface_color_data.replace_image_texture(source, mesh));
    ModelVolume *modifier = object->add_volume(make_cube(.2, 2., 2.), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    modifier->set_offset(Vec3d(.4, -.1, -1.)); modifier->config.set("extruder", 2);
    MixedFilamentManager mixed; const std::vector<std::string> palette {"#0000FF", "#FF0000"};
    TextureMappingRegionBaseSnapshot regions(*object, *volume, mixed, palette);
    TextureMappingTargetColorResolver targets(*object, *volume, mixed, palette);
    REQUIRE(regions.valid()); REQUIRE(targets.valid());
    MeshTextureAtlasLayoutParameters options; options.atlas_size = 64; options.atlas_pixel_budget = 64 * 64;
    const auto layout = build_mesh_texture_atlas_layout(mesh, options);
    REQUIRE(layout.succeeded());
    REQUIRE(layout.texture.triangle_uvs[0].uv != layout.texture.triangle_uvs[1].uv);
    const auto output = regional_preview_targets(layout.texture, mesh, regions, targets);
    const float a = float(alpha) / 255.f;
    require_regional_preview_rgb(output, mesh, 0, Vec3d(.4, .5, .1), {{1.f - a, a, 0.f}});
    require_regional_preview_rgb(output, mesh, 1, Vec3d(.4, .5, .1),
        missing_second_uv ? SolverColorRGB{{0.f, 0.f, 1.f}} : SolverColorRGB{{0.f, a, 1.f - a}});
    CHECK(source == original);
    CHECK(*volume->surface_color_data.image_texture() == original);
}

TEST_CASE("Preview-only atlas layout cancellation and malformed mesh do not publish pixels",
          "[texture_mapping][preview][region-colors][cancel]")
{
    auto mesh = target_preview_mesh();
    MeshTextureAtlasLayoutParameters options; options.atlas_size = 32; options.atlas_pixel_budget = 32 * 32;
    const auto canceled = build_mesh_texture_atlas_layout(mesh, options, [] { return true; });
    CHECK(canceled.status == ImageProjectionStatus::Canceled);
    CHECK_FALSE(canceled.texture.valid());
    mesh.indices[0][1] = 90;
    const auto invalid = build_mesh_texture_atlas_layout(mesh, options);
    CHECK(invalid.status == ImageProjectionStatus::InvalidMesh);
    CHECK_FALSE(invalid.texture.valid());
}

TEST_CASE("Private regional target atlases resolve height boundaries inside a large source face",
          "[texture_mapping][preview][region-colors][height-range]")
{
    auto mesh = target_preview_mesh();
    mesh.vertices[2] = Vec3f(0.f, 0.f, 1.f);
    Model model; ModelObject *object = model.add_object(); object->config.set("extruder", 1);
    object->add_instance();
    object->layer_config_ranges[std::make_pair(.4, .6)].set("extruder", 2);
    ModelVolume *volume = object->add_volume(TriangleMesh(mesh), ModelVolumeType::MODEL_PART, false, false);
    MixedFilamentManager mixed; const std::vector<std::string> palette {"#0000FF", "#FF0000"};
    TextureMappingRegionBaseSnapshot regions(*object, *volume, mixed, palette);
    TextureMappingTargetColorResolver targets(*object, *volume, mixed, palette);
    REQUIRE(regions.valid()); REQUIRE(regions.has_overrides()); REQUIRE(targets.valid());
    MeshTextureAtlasLayoutParameters options; options.atlas_size = 64; options.atlas_pixel_budget = 64 * 64;
    const auto layout = build_mesh_texture_atlas_layout(mesh, options);
    REQUIRE(layout.succeeded());
    const auto output = regional_preview_targets(layout.texture, mesh, regions, targets);
    require_regional_preview_rgb(output, mesh, 0, Vec3d(.4, .1, .5), {{1.f, 0.f, 0.f}});
    require_regional_preview_rgb(output, mesh, 0, Vec3d(.8, .1, .1), {{0.f, 0.f, 1.f}});
    require_regional_preview_rgb(output, mesh, 0, Vec3d(.1, .1, .8), {{0.f, 0.f, 1.f}});
    CHECK_FALSE(volume->surface_color_data.has_active_source());
}


TEST_CASE("Lazy regional preview preserves eager image painting and simulation",
          "[texture_mapping][preview][region-colors][region-preview-lazy]")
{
    const int alpha = GENERATE(-1, 0, 128, 255);
    const bool painted = GENERATE(false, true);
    const bool simulate = GENERATE(false, true);
    CAPTURE(alpha, painted, simulate);
    const auto mesh = target_preview_mesh();
    Model model; ModelObject *object = model.add_object();
    object->config.set("extruder", 1); object->add_instance();
    ModelVolume *volume = object->add_volume(TriangleMesh(mesh), ModelVolumeType::MODEL_PART, false, false);
    if (painted) volume->mmu_segmentation_facets.set_triangle_from_string(0, "08483");
    if (alpha >= 0) {
        auto source = target_preview_image();
        for (size_t index = 0; index < source.image.pixels_rgba.size(); index += 4) {
            source.image.pixels_rgba[index] = 255;
            source.image.pixels_rgba[index + 1] = 255;
            source.image.pixels_rgba[index + 2] = 0;
            source.image.pixels_rgba[index + 3] = uint8_t(alpha);
        }
        REQUIRE(volume->surface_color_data.replace_image_texture(source, mesh));
    }
    ModelVolume *modifier = object->add_volume(make_cube(.2, 2., 2.), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    modifier->set_offset(Vec3d(.4, -.1, -1.)); modifier->config.set("extruder", 3);
    const auto source_timestamp = volume->surface_color_data.timestamp();
    const auto paint_timestamp = volume->mmu_segmentation_facets.timestamp();
    MixedFilamentManager mixed;
    const std::vector<std::string> palette {"#0000FF", "#FF0000", "#00FF00"};
    TextureMappingRegionBaseSnapshot regions(*object, *volume, mixed, palette);
    TextureMappingTargetColorResolver targets(*object, *volume, mixed, palette);
    REQUIRE(regions.valid()); REQUIRE(targets.valid());
    MeshTextureAtlasLayoutParameters options; options.atlas_size = 64; options.atlas_pixel_budget = 64 * 64;
    const auto layout = build_mesh_texture_atlas_layout(mesh, options);
    REQUIRE(layout.succeeded());
    auto lazy = regional_preview_targets(layout.texture, mesh, regions, targets);
    ImageTextureData eager = layout.texture;
    const SurfaceTextureTargetSamplerWithPosition reference =
        [&](size_t triangle, const Vec3d &point, const Vec3d &weights) -> std::optional<SolverColorRGB> {
            const auto base = regions.sample(point);
            if (base.outcome != TextureMappingSampleOutcome::Hit) return std::nullopt;
            const auto sample = targets.sample_barycentric(triangle, weights, base.rgb);
            return sample.outcome == TextureMappingSampleOutcome::Hit && sample.raw_channels == 0 ?
                std::optional<SolverColorRGB>(sample.rgb) : std::nullopt;
        };
    REQUIRE(build_surface_texture_target_raster_with_position(layout.texture, mesh, *regions.base_rgb(), reference, eager.image));
    REQUIRE(lazy.image == eager.image);
    SurfaceColorPreviewSpecification specification;
    specification.ready = specification.simulation_parameters_valid = true;
    specification.simulate_result_colors = simulate;
    specification.component_colors = {{{0.f, 0.f, 1.f}}, {{1.f, 0.f, 0.f}}, {{0.f, 1.f, 0.f}}};
    specification.sidewall_options.modulation_mode = TextureMappingModulationMode::LineWidth;
    specification.base_outer_width_mm = specification.maximum_outer_width_mm = .95;
    specification.minimum_outer_width_mm = .32; specification.layer_height_mm = .08;
    specification.global_strength = 1.;
    RgbaRaster lazy_display, eager_display;
    REQUIRE(build_surface_texture_preview_raster(lazy, mesh, specification, lazy_display));
    REQUIRE(build_surface_texture_preview_raster(eager, mesh, specification, eager_display));
    CHECK(lazy_display == eager_display);
    CHECK(volume->surface_color_data.timestamp() == source_timestamp);
    CHECK(volume->mmu_segmentation_facets.timestamp() == paint_timestamp);
}


namespace {
indexed_triangle_set parallel_preview_mesh()
{
    auto mesh = target_preview_mesh();
    mesh.vertices.insert(mesh.vertices.end(), {Vec3f(2, 0, 0), Vec3f(3, 0, 0), Vec3f(2, 1, 0)});
    mesh.indices.push_back(Vec3i32(3, 4, 5));
    return mesh;
}

ImageTextureData parallel_preview_layout(SurfaceUvOrigin origin, uint32_t dimension = 512)
{
    ImageTextureData layout;
    layout.image.width = layout.image.height = dimension;
    layout.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    layout.image.pixels_rgba.assign(size_t(dimension) * dimension * 4, 0);
    layout.uv_map_generator_version = 1;
    layout.sampling.uv_origin = origin;
    for (size_t index = 0; index < 2; ++index) {
        SurfaceTriangleUv uv;
        uv.valid = 1;
        // Two disjoint rectangular islands; their unused triangle corners
        // exercise nearest-edge padding, with exact binary UV coordinates.
        const float x = float(index == 0 ? 8.5 : 264.5);
        uv.uv = {Vec2f(x / 512.f, 8.5f / 512.f),
                 Vec2f((x + 239.f) / 512.f, 8.5f / 512.f),
                 Vec2f(x / 512.f, 247.5f / 512.f)};
        layout.triangle_uvs.push_back(uv);
    }
    return layout;
}
} // namespace

TEST_CASE("Parallel private target rasters exactly preserve image alpha paint and regional colors",
          "[texture_mapping][preview][first-display-parallel][alpha][region-colors]")
{
    const int alpha = GENERATE(-1, 0, 128, 255);
    const bool painted = GENERATE(false, true);
    const auto origin = GENERATE(SurfaceUvOrigin::TopLeft, SurfaceUvOrigin::BottomLeft);
    CAPTURE(alpha, painted, int(origin));
    const auto mesh = parallel_preview_mesh();
    Model model; ModelObject *object = model.add_object();
    object->config.set("extruder", 1); object->add_instance();
    ModelVolume *volume = object->add_volume(TriangleMesh(mesh), ModelVolumeType::MODEL_PART, false, false);
    if (painted) {
        TriangleSelector selector(volume->mesh());
        selector.set_facet(0, static_cast<EnforcerBlockerType>(2));
        volume->mmu_segmentation_facets.set(selector);
    }
    if (alpha >= 0) {
        auto source = target_preview_image();
        source.triangle_uvs.push_back(source.triangle_uvs.front());
        for (size_t index = 0; index < source.image.pixels_rgba.size(); index += 4) {
            source.image.pixels_rgba[index] = source.image.pixels_rgba[index + 1] = 255;
            source.image.pixels_rgba[index + 2] = 0;
            source.image.pixels_rgba[index + 3] = uint8_t(alpha);
        }
        REQUIRE(volume->surface_color_data.replace_image_texture(source, mesh));
    }
    ModelVolume *modifier = object->add_volume(make_cube(.2, 2., 2.), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    modifier->set_offset(Vec3d(.4, -.1, -1.)); modifier->config.set("extruder", 3);
    const auto source_timestamp = volume->surface_color_data.timestamp();
    const auto paint_timestamp = volume->mmu_segmentation_facets.timestamp();
    MixedFilamentManager mixed;
    const std::vector<std::string> palette {"#0000FF", "#FF0000", "#00FF00"};
    TextureMappingRegionBaseSnapshot regions(*object, *volume, mixed, palette);
    TextureMappingTargetColorResolver targets(*object, *volume, mixed, palette);
    REQUIRE(regions.valid()); REQUIRE(targets.valid()); REQUIRE(regions.base_rgb());
    MeshTextureAtlasLayoutParameters options;
    options.atlas_size = 512; options.atlas_pixel_budget = 512 * 512;
    options.preferred_padding_texels = 2;
    const auto atlas = build_mesh_texture_atlas_layout(mesh, options);
    REQUIRE(atlas.succeeded());
    auto layout = atlas.texture;
    layout.sampling.uv_origin = origin;
    const auto original_layout = layout;
    const SurfaceTextureTargetSamplerWithPosition sample =
        [&](size_t triangle, const Vec3d &, const Vec3d &weights) -> std::optional<SolverColorRGB> {
            const auto color = targets.sample_barycentric(triangle, weights, regions);
            return color.outcome == TextureMappingSampleOutcome::Hit ?
                std::optional<SolverColorRGB>(color.rgb) : std::nullopt;
        };
    RgbaRaster serial, parallel;
    REQUIRE(build_surface_texture_target_raster_with_position(layout, mesh, *regions.base_rgb(), sample, serial, {}, 1));
    REQUIRE(build_surface_texture_target_raster_with_position(layout, mesh, *regions.base_rgb(), sample, parallel, {}, 4));
    CHECK(parallel == serial);
    CHECK(parallel.alpha_mode == RgbaRasterAlphaMode::Opaque);
    ImageTextureData sampled = layout; sampled.image = parallel;
    for (size_t triangle = 0; triangle < mesh.indices.size(); ++triangle)
        for (const Vec3d &weights : {Vec3d(.4, .5, .1), Vec3d(.8, .1, .1)}) {
            const auto expected = targets.sample_barycentric(triangle, weights, regions);
            REQUIRE(expected.outcome == TextureMappingSampleOutcome::Hit);
            require_regional_preview_rgb(sampled, mesh, triangle, weights, expected.rgb);
        }
    CHECK(layout == original_layout);
    CHECK(volume->surface_color_data.timestamp() == source_timestamp);
    CHECK(volume->mmu_segmentation_facets.timestamp() == paint_timestamp);
}

TEST_CASE("All target raster entry points preserve exact padded pixels across UV origins",
          "[texture_mapping][preview][first-display-parallel][padding]")
{
    const int api = GENERATE(0, 1, 2);
    const auto origin = GENERATE(SurfaceUvOrigin::TopLeft, SurfaceUvOrigin::BottomLeft);
    CAPTURE(api, int(origin));
    const auto mesh = parallel_preview_mesh();
    const auto layout = parallel_preview_layout(origin);
    const SolverColorRGB base {{.1f, .2f, .3f}};
    std::mutex mutex;
    std::set<std::thread::id> workers;
    auto record = [&] { std::lock_guard<std::mutex> lock(mutex); workers.insert(std::this_thread::get_id()); };
    const SurfaceTextureTargetSamplerWithPosition precise = [&](size_t triangle, const Vec3d &point, const Vec3d &) {
        record(); return std::optional<SolverColorRGB>({{float(point.x() - 2. * triangle), float(point.y()), .25f}});
    };
    const SurfaceTextureTargetSamplerBarycentric barycentric = [&](size_t, const Vec3d &weights) {
        record(); return std::optional<SolverColorRGB>({{float(weights.y()), float(weights.z()), .25f}});
    };
    const SurfaceTextureTargetSampler legacy = [&](size_t triangle, const Vec3f &point) {
        record(); return std::optional<SolverColorRGB>({{point.x() - 2.f * float(triangle), point.y(), .25f}});
    };
    auto build = [&](RgbaRaster &output, size_t threads) {
        if (api == 0) return build_surface_texture_target_raster_with_position(layout, mesh, base, precise, output, {}, threads);
        if (api == 1) return build_surface_texture_target_raster_barycentric(layout, mesh, base, barycentric, output, {}, threads);
        return build_surface_texture_target_raster(layout, mesh, base, legacy, output, {}, threads);
    };
    RgbaRaster serial, parallel;
    REQUIRE(build(serial, 1));
    workers.clear();
    REQUIRE(build(parallel, 4));
    CHECK(parallel == serial);
    CHECK(workers.size() >= 1);
    CHECK(workers.size() <= 4);
    if (std::thread::hardware_concurrency() >= 4)
        CHECK(workers.size() > 1);
    const size_t raster_y = origin == SurfaceUvOrigin::BottomLeft ? 511 - 247 : 247;
    const size_t corner = (raster_y * 512 + 247) * 4;
    // The empty half of an island rectangle is clamped to the BC midpoint.
    CHECK(parallel.pixels_rgba[corner] == 128);
    CHECK(parallel.pixels_rgba[corner + 1] == 128);
    CHECK(parallel.pixels_rgba[corner + 2] == 64);
    CHECK(parallel.pixels_rgba[corner + 3] == 255);
    const size_t background = (size_t(511) * 512 + 511) * 4;
    CHECK(parallel.pixels_rgba[background] == 26);
    CHECK(parallel.pixels_rgba[background + 1] == 51);
    CHECK(parallel.pixels_rgba[background + 2] == 77);
}

TEST_CASE("Parallel target raster failures and cancellation never publish partial pixels",
          "[texture_mapping][preview][first-display-parallel][cancel]")
{
    const size_t threads = GENERATE(size_t(1), size_t(4));
    CAPTURE(threads);
    auto mesh = parallel_preview_mesh();
    auto layout = parallel_preview_layout(SurfaceUvOrigin::BottomLeft);
    const auto original = layout;
    const auto previous = target_preview_image().image;
    RgbaRaster output = previous;
    const SolverColorRGB base {{0.f, 0.f, 1.f}};
    const SurfaceTextureTargetSamplerBarycentric target = [](size_t, const Vec3d &) {
        return std::optional<SolverColorRGB>({{1.f, 0.f, 0.f}});
    };
    SECTION("Invalid vertex index") {
        mesh.indices.back()[2] = int(mesh.vertices.size());
        CHECK_FALSE(build_surface_texture_target_raster_barycentric(layout, mesh, base, target, output, {}, threads));
    }
    SECTION("Overlapping islands") {
        layout.triangle_uvs.back() = layout.triangle_uvs.front();
        CHECK_FALSE(build_surface_texture_target_raster_barycentric(layout, mesh, base, target, output, {}, threads));
    }
    SECTION("Output aliases the source") {
        const auto image = layout.image;
        CHECK_FALSE(build_surface_texture_target_raster_barycentric(layout, mesh, base, target, layout.image, {}, threads));
        CHECK(layout.image == image);
    }
    SECTION("Missing target sample") {
        const SurfaceTextureTargetSamplerBarycentric missing = [](size_t, const Vec3d &) -> std::optional<SolverColorRGB> { return std::nullopt; };
        CHECK_FALSE(build_surface_texture_target_raster_barycentric(layout, mesh, base, missing, output, {}, threads));
    }
    SECTION("Nonfinite color") {
        const SurfaceTextureTargetSamplerBarycentric invalid = [](size_t, const Vec3d &) {
            return std::optional<SolverColorRGB>({{std::numeric_limits<float>::quiet_NaN(), 0.f, 0.f}});
        };
        CHECK_FALSE(build_surface_texture_target_raster_barycentric(layout, mesh, base, invalid, output, {}, threads));
    }
    SECTION("Throwing parallel callback") {
        // Default/scalar exception propagation remains the legacy contract.
        if (threads == 4 && std::thread::hardware_concurrency() >= 4) {
            const SurfaceTextureTargetSamplerBarycentric throwing = [](size_t, const Vec3d &) -> std::optional<SolverColorRGB> {
                throw std::runtime_error("target callback test failure");
            };
            CHECK_FALSE(build_surface_texture_target_raster_barycentric(layout, mesh, base, throwing, output, {}, threads));
        } else {
            SUCCEED("Parallel callback exception handling requires an available worker");
        }
    }
    SECTION("Canceled before work") {
        CHECK_FALSE(build_surface_texture_target_raster_barycentric(layout, mesh, base, target, output, [] { return true; }, threads));
    }
    SECTION("Canceled after target sampling starts") {
        std::atomic<size_t> calls {0};
        std::atomic<bool> cancellation_from_worker {false};
        const std::thread::id caller = std::this_thread::get_id();
        const SurfaceTextureTargetSamplerBarycentric counted = [&](size_t, const Vec3d &) {
            calls.fetch_add(1, std::memory_order_relaxed);
            return std::optional<SolverColorRGB>({{1.f, 0.f, 0.f}});
        };
        const auto canceled = [&] {
            if (std::this_thread::get_id() != caller)
                cancellation_from_worker.store(true, std::memory_order_relaxed);
            return calls.load(std::memory_order_relaxed) >= 128;
        };
        CHECK_FALSE(build_surface_texture_target_raster_barycentric(layout, mesh, base, counted, output, canceled, threads));
        CHECK(calls.load() >= 128);
        CHECK_FALSE(cancellation_from_worker.load());
    }
    CHECK(output == previous);
    CHECK(original.image == layout.image);
}

TEST_CASE("Small target rasters keep the serial compatibility path when parallelism is requested",
          "[texture_mapping][preview][first-display-parallel][small]")
{
    const auto layout = target_preview_image();
    const auto mesh = target_preview_mesh();
    const std::thread::id caller = std::this_thread::get_id();
    std::atomic<bool> used_other_thread {false};
    std::atomic<size_t> sampled {0};
    const SurfaceTextureTargetSamplerBarycentric sample = [&](size_t, const Vec3d &weights) {
        if (std::this_thread::get_id() != caller) used_other_thread.store(true);
        sampled.fetch_add(1);
        return std::optional<SolverColorRGB>({{float(weights.y()), float(weights.z()), .5f}});
    };
    RgbaRaster serial, requested_parallel;
    REQUIRE(build_surface_texture_target_raster_barycentric(layout, mesh, {{0.f, 0.f, 1.f}}, sample, serial));
    sampled.store(0);
    REQUIRE(build_surface_texture_target_raster_barycentric(layout, mesh, {{0.f, 0.f, 1.f}}, sample, requested_parallel, {}, 4));
    CHECK(requested_parallel == serial);
    CHECK(sampled.load() == 4);
    CHECK_FALSE(used_other_thread.load());
}


TEST_CASE("Parallel odd-sized atlas ownership preserves first last and unaligned row pixels",
          "[texture_mapping][preview][first-display-parallel][padding][odd]")
{
    const auto origin = GENERATE(SurfaceUvOrigin::TopLeft, SurfaceUvOrigin::BottomLeft);
    CAPTURE(int(origin));
    const auto mesh = parallel_preview_mesh();
    ImageTextureData layout;
    constexpr size_t width = 513, height = 257;
    layout.image.width = width; layout.image.height = height;
    layout.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    layout.image.pixels_rgba.assign(width * height * 4, 0);
    layout.uv_map_generator_version = 1;
    layout.sampling.uv_origin = origin;
    SurfaceTriangleUv first, last;
    first.valid = last.valid = 1;
    first.uv = {Vec2f(.5f / width, .5f / height), Vec2f(255.5f / width, .5f / height), Vec2f(.5f / width, 256.5f / height)};
    last.uv = {Vec2f(257.5f / width, .5f / height), Vec2f(512.5f / width, .5f / height), Vec2f(512.5f / width, 256.5f / height)};
    layout.triangle_uvs = {first, last};
    const SurfaceTextureTargetSamplerBarycentric target = [](size_t triangle, const Vec3d &weights) {
        return std::optional<SolverColorRGB>({{float(weights.y()), float(weights.z()), .25f + .5f * float(triangle)}});
    };
    RgbaRaster serial, parallel;
    REQUIRE(build_surface_texture_target_raster_barycentric(layout, mesh, {{.1f, .2f, .3f}}, target, serial, {}, 1));
    REQUIRE(build_surface_texture_target_raster_barycentric(layout, mesh, {{.1f, .2f, .3f}}, target, parallel, {}, 4));
    CHECK(parallel == serial);
    CHECK(parallel.pixels_rgba.size() / 4 % 64 == 1);
    const size_t first_row = origin == SurfaceUvOrigin::TopLeft ? 0 : height - 1;
    const size_t last_row = origin == SurfaceUvOrigin::TopLeft ? height - 1 : 0;
    const size_t begin = first_row * width * 4;
    const size_t end = (last_row * width + width - 1) * 4;
    CHECK(parallel.pixels_rgba[begin] == 0);
    CHECK(parallel.pixels_rgba[begin + 1] == 0);
    CHECK(parallel.pixels_rgba[begin + 2] == 64);
    CHECK(parallel.pixels_rgba[end] == 0);
    CHECK(parallel.pixels_rgba[end + 1] == 255);
    CHECK(parallel.pixels_rgba[end + 2] == 191);
    // A one-column gap separates the islands, including rows whose bit words
    // straddle the 32-row tile boundary used by the parallel implementation.
    for (size_t row : {size_t(0), size_t(31), size_t(32), size_t(255), size_t(256)}) {
        const size_t offset = (row * width + 256) * 4;
        CHECK(parallel.pixels_rgba[offset] == 26);
        CHECK(parallel.pixels_rgba[offset + 1] == 51);
        CHECK(parallel.pixels_rgba[offset + 2] == 77);
        CHECK(parallel.pixels_rgba[offset + 3] == 255);
    }
}


namespace {
struct PreviewCallbackCopyRegistry {
    struct Entry { size_t calls = 0; std::set<std::thread::id> threads; };
    std::mutex mutex;
    std::vector<Entry> entries;
    size_t allocate() {
        std::lock_guard<std::mutex> lock(mutex);
        entries.emplace_back(); return entries.size() - 1;
    }
};
struct PreviewCallbackCopyState {
    std::shared_ptr<PreviewCallbackCopyRegistry> registry;
    size_t index;
    size_t local_calls = 0;
    explicit PreviewCallbackCopyState(std::shared_ptr<PreviewCallbackCopyRegistry> value)
        : registry(std::move(value)), index(registry->allocate()) {}
    PreviewCallbackCopyState(const PreviewCallbackCopyState &other)
        : registry(other.registry), index(registry->allocate()) {}
    PreviewCallbackCopyState(PreviewCallbackCopyState &&) = default;
    void visit() {
        // Keep even a broken shared-callback implementation free of test UB.
        std::lock_guard<std::mutex> lock(registry->mutex);
        ++local_calls;
        auto &entry = registry->entries[index];
        entry.calls = local_calls;
        entry.threads.insert(std::this_thread::get_id());
    }
};

struct PreviewLocalQueryFixture {
    indexed_triangle_set mesh = parallel_preview_mesh();
    Model model;
    ModelObject *object = nullptr;
    ModelVolume *volume = nullptr;
    MixedFilamentManager mixed;
    std::vector<std::string> colors {"#0000FF", "#FF0000", "#00FF00"};
    PreviewLocalQueryFixture(int alpha, bool painted) {
        object = model.add_object(); object->config.set("extruder", 1); object->add_instance();
        volume = object->add_volume(TriangleMesh(mesh), ModelVolumeType::MODEL_PART, false, false);
        if (painted) {
            TriangleSelector selector(volume->mesh());
            selector.set_facet(0, static_cast<EnforcerBlockerType>(2));
            volume->mmu_segmentation_facets.set(selector);
        }
        if (alpha >= 0) {
            auto source = target_preview_image();
            source.triangle_uvs.push_back(source.triangle_uvs.front());
            for (size_t i = 0; i < source.image.pixels_rgba.size(); i += 4) {
                source.image.pixels_rgba[i] = source.image.pixels_rgba[i + 1] = 255;
                source.image.pixels_rgba[i + 2] = 0; source.image.pixels_rgba[i + 3] = uint8_t(alpha);
            }
            REQUIRE(volume->surface_color_data.replace_image_texture(source, mesh));
        }
        auto *modifier = object->add_volume(make_cube(.2, 2., 2.), ModelVolumeType::PARAMETER_MODIFIER, false, false);
        modifier->set_offset(Vec3d(.4, -.1, -1.)); modifier->config.set("extruder", 3);
    }
    ImageTextureData layout(SurfaceUvOrigin origin) const {
        MeshTextureAtlasLayoutParameters options;
        options.atlas_size = 512; options.atlas_pixel_budget = 512 * 512;
        const auto atlas = build_mesh_texture_atlas_layout(mesh, options);
        REQUIRE(atlas.succeeded());
        auto output = atlas.texture; output.sampling.uv_origin = origin;
        return output;
    }
};
} // namespace

TEST_CASE("Parallel preview adapters copy mutable target callback state for each execution worker",
          "[texture_mapping][preview][local-query][callback-copy]")
{
    const int api = GENERATE(0, 1, 2);
    CAPTURE(api);
    const auto mesh = parallel_preview_mesh();
    const auto layout = parallel_preview_layout(SurfaceUvOrigin::TopLeft);
    const auto registry = std::make_shared<PreviewCallbackCopyRegistry>();
    const SurfaceTextureTargetSamplerWithPosition position =
        [state = PreviewCallbackCopyState(registry)](size_t triangle, const Vec3d &point, const Vec3d &) mutable {
            state.visit(); return std::optional<SolverColorRGB>({{float(point.x() - 2. * triangle), float(point.y()), .25f}});
        };
    const SurfaceTextureTargetSamplerBarycentric barycentric =
        [state = PreviewCallbackCopyState(registry)](size_t, const Vec3d &weights) mutable {
            state.visit(); return std::optional<SolverColorRGB>({{float(weights.y()), float(weights.z()), .25f}});
        };
    const SurfaceTextureTargetSampler legacy =
        [state = PreviewCallbackCopyState(registry)](size_t triangle, const Vec3f &point) mutable {
            state.visit(); return std::optional<SolverColorRGB>({{point.x() - 2.f * float(triangle), point.y(), .25f}});
        };
    RgbaRaster serial, parallel;
    if (api == 0) {
        const SurfaceTextureTargetSamplerWithPosition oracle = [](size_t triangle, const Vec3d &point, const Vec3d &) {
            return std::optional<SolverColorRGB>({{float(point.x() - 2. * triangle), float(point.y()), .25f}});
        };
        REQUIRE(build_surface_texture_target_raster_with_position(layout, mesh, {{0.f, 0.f, 1.f}}, oracle, serial));
        REQUIRE(build_surface_texture_target_raster_with_position(layout, mesh, {{0.f, 0.f, 1.f}}, position, parallel, {}, 4));
    } else if (api == 1) {
        const SurfaceTextureTargetSamplerBarycentric oracle = [](size_t, const Vec3d &weights) {
            return std::optional<SolverColorRGB>({{float(weights.y()), float(weights.z()), .25f}});
        };
        REQUIRE(build_surface_texture_target_raster_barycentric(layout, mesh, {{0.f, 0.f, 1.f}}, oracle, serial));
        REQUIRE(build_surface_texture_target_raster_barycentric(layout, mesh, {{0.f, 0.f, 1.f}}, barycentric, parallel, {}, 4));
    } else {
        const SurfaceTextureTargetSampler oracle = [](size_t triangle, const Vec3f &point) {
            return std::optional<SolverColorRGB>({{point.x() - 2.f * float(triangle), point.y(), .25f}});
        };
        REQUIRE(build_surface_texture_target_raster(layout, mesh, {{0.f, 0.f, 1.f}}, oracle, serial));
        REQUIRE(build_surface_texture_target_raster(layout, mesh, {{0.f, 0.f, 1.f}}, legacy, parallel, {}, 4));
    }
    CHECK(parallel == serial);
    size_t active_copies = 0, calls = 0;
    for (const auto &entry : registry->entries) if (entry.calls != 0) {
        ++active_copies; calls += entry.calls;
        CHECK(entry.threads.size() == 1);
    }
    CHECK(calls > 1000);
    CHECK(active_copies <= 4);
    if (std::thread::hardware_concurrency() >= 4) CHECK(active_copies > 1);
}

TEST_CASE("Worker-local regional cursors preserve every preview pixel against typed and uncached oracles",
          "[texture_mapping][preview][local-query][alpha][region-colors]")
{
    const int alpha = GENERATE(-1, 0, 128, 255);
    const bool painted = GENERATE(false, true);
    const auto origin = GENERATE(SurfaceUvOrigin::TopLeft, SurfaceUvOrigin::BottomLeft);
    CAPTURE(alpha, painted, int(origin));
    PreviewLocalQueryFixture fixture(alpha, painted);
    auto &object = *fixture.object; auto &volume = *fixture.volume;
    const auto source_timestamp = volume.surface_color_data.timestamp();
    const auto paint_timestamp = volume.mmu_segmentation_facets.timestamp();
    TextureMappingRegionBaseSnapshot regions(object, volume, fixture.mixed, fixture.colors);
    TextureMappingRegionBaseSnapshot oracle(object, volume, fixture.mixed, fixture.colors, 1, object.instances[0], false);
    TextureMappingTargetColorResolver targets(object, volume, fixture.mixed, fixture.colors);
    REQUIRE(regions.valid()); REQUIRE(oracle.valid()); REQUIRE(targets.valid()); REQUIRE(regions.base_rgb());
    const auto layout = fixture.layout(origin);
    const auto unchanged_layout = layout;
    const SurfaceTextureTargetSamplerWithPosition typed =
        [&](size_t triangle, const Vec3d &, const Vec3d &weights) -> std::optional<SolverColorRGB> {
            const auto color = targets.sample_barycentric(triangle, weights, regions);
            return color.outcome == TextureMappingSampleOutcome::Hit ? std::optional<SolverColorRGB>(color.rgb) : std::nullopt;
        };
    const SurfaceTextureTargetSamplerWithPosition exact =
        [&](size_t triangle, const Vec3d &, const Vec3d &weights) -> std::optional<SolverColorRGB> {
            const auto color = targets.sample_barycentric(triangle, weights, oracle);
            return color.outcome == TextureMappingSampleOutcome::Hit ? std::optional<SolverColorRGB>(color.rgb) : std::nullopt;
        };
    const SurfaceTextureTargetSamplerWithPosition local =
        [&, cursor = TextureMappingRegionBaseQueryCursor{}](size_t triangle, const Vec3d &, const Vec3d &weights) mutable -> std::optional<SolverColorRGB> {
            const auto color = targets.sample_barycentric(triangle, weights, regions, cursor);
            return color.outcome == TextureMappingSampleOutcome::Hit ? std::optional<SolverColorRGB>(color.rgb) : std::nullopt;
        };
    RgbaRaster old_typed, uncached, local_serial, local_parallel;
    REQUIRE(build_surface_texture_target_raster_with_position(layout, fixture.mesh, *regions.base_rgb(), typed, old_typed));
    REQUIRE(build_surface_texture_target_raster_with_position(layout, fixture.mesh, *regions.base_rgb(), exact, uncached));
    REQUIRE(build_surface_texture_target_raster_with_position(layout, fixture.mesh, *regions.base_rgb(), local, local_serial, {}, 1));
    REQUIRE(build_surface_texture_target_raster_with_position(layout, fixture.mesh, *regions.base_rgb(), local, local_parallel, {}, 4));
    CHECK(local_serial == old_typed);
    CHECK(local_parallel == old_typed);
    CHECK(local_parallel == uncached);
    CHECK(layout == unchanged_layout);
    CHECK(volume.surface_color_data.timestamp() == source_timestamp);
    CHECK(volume.mmu_segmentation_facets.timestamp() == paint_timestamp);
}

TEST_CASE("Canceled or throwing worker-local preview queries do not publish partial output",
          "[texture_mapping][preview][local-query][cancel]")
{
    PreviewLocalQueryFixture fixture(128, true);
    TextureMappingRegionBaseSnapshot regions(*fixture.object, *fixture.volume, fixture.mixed, fixture.colors);
    TextureMappingTargetColorResolver targets(*fixture.object, *fixture.volume, fixture.mixed, fixture.colors);
    REQUIRE(regions.valid()); REQUIRE(targets.valid()); REQUIRE(regions.base_rgb());
    const auto layout = fixture.layout(SurfaceUvOrigin::BottomLeft);
    const auto previous = target_preview_image().image;
    RgbaRaster output = previous;
    std::atomic<size_t> calls {0};
    bool throw_after_query = false;
    const SurfaceTextureTargetSamplerWithPosition local =
        [&, cursor = TextureMappingRegionBaseQueryCursor{}](size_t triangle, const Vec3d &, const Vec3d &weights) mutable -> std::optional<SolverColorRGB> {
            const auto color = targets.sample_barycentric(triangle, weights, regions, cursor);
            const auto count = calls.fetch_add(1, std::memory_order_relaxed) + 1;
            if (throw_after_query && count >= 128) throw std::runtime_error("worker-local preview test failure");
            return color.outcome == TextureMappingSampleOutcome::Hit ? std::optional<SolverColorRGB>(color.rgb) : std::nullopt;
        };
    SECTION("Cancellation after cursor use") {
        const auto canceled = [&] { return calls.load(std::memory_order_relaxed) >= 128; };
        CHECK_FALSE(build_surface_texture_target_raster_with_position(layout, fixture.mesh, *regions.base_rgb(), local, output, canceled, 4));
        CHECK(calls.load() >= 128);
    }
    SECTION("Exception after cursor use") {
        if (std::thread::hardware_concurrency() >= 4) {
            throw_after_query = true;
            CHECK_FALSE(build_surface_texture_target_raster_with_position(layout, fixture.mesh, *regions.base_rgb(), local, output, {}, 4));
            CHECK(calls.load() >= 128);
        } else {
            SUCCEED("Parallel exception contract requires an available worker");
        }
    }
    CHECK(output == previous);
}

TEST_CASE("Preview resolves original Mapping keys using each object's mode defaults",
          "[texture_mapping][preview][shared-mode-controls]")
{
    const bool path_mode = GENERATE(false, true);
    const auto process = DynamicPrintConfig::full_print_config();
    SurfaceColorPreviewSpecification specification;
    specification.sidewall_options.modulation_mode = path_mode ?
        TextureMappingModulationMode::PerimeterPathV2 : TextureMappingModulationMode::LineWidth;
    REQUIRE(configure_surface_color_preview(specification, process));
    CHECK(specification.maximum_outer_width_mm == Approx(.8));
    CHECK(specification.global_strength == Approx(.9));
    CHECK(specification.minimum_outer_width_mm == Approx(.32));
}

TEST_CASE("Sparse object Mapping overrides win over either mode without mutating process defaults",
          "[texture_mapping][preview][shared-mode-controls]")
{
    const bool path_mode = GENERATE(false, true);
    auto process = DynamicPrintConfig::full_print_config();
    process.set("texture_mapping_max_outer_wall_width", .9);
    DynamicPrintConfig object;
    object.set("texture_mapping_max_outer_wall_width", .7, true);
    object.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(75.));
    SurfaceColorPreviewSpecification specification;
    specification.sidewall_options.modulation_mode = path_mode ?
        TextureMappingModulationMode::PerimeterPathV2 : TextureMappingModulationMode::LineWidth;
    REQUIRE(configure_surface_color_preview(specification, process, &object));
    CHECK(specification.maximum_outer_width_mm == Approx(.7));
    CHECK(specification.global_strength == Approx(.75));
    object.erase("texture_mapping_max_outer_wall_width");
    REQUIRE(configure_surface_color_preview(specification, process, &object));
    CHECK(specification.maximum_outer_width_mm == Approx(path_mode ? .8 : .9));
    CHECK(specification.global_strength == Approx(.75));
    CHECK(process.opt_float("texture_mapping_max_outer_wall_width") == Approx(.9));
    process.set("texture_mapping_min_outer_wall_width", .85);
    CHECK(configure_surface_color_preview(specification, process, &object) == !path_mode);
}
