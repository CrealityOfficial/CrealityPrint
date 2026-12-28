#include <catch2/catch.hpp>

#include "libslic3r/ImageProjectionCore.hpp"
#include "libslic3r/ImageProjectionRawAtlas.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include <boost/filesystem.hpp>
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/TextureMappingTargetColor.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <atomic>
#include <thread>

using namespace Slic3r;

namespace {
TriangleMesh target_triangle()
{
    indexed_triangle_set mesh;
    mesh.vertices = {Vec3f(-0.5f, -0.5f, 0.f), Vec3f(0.5f, -0.5f, 0.f), Vec3f(0.f, 0.5f, 0.f)};
    mesh.indices = {Vec3i32(0, 1, 2)};
    return TriangleMesh(std::move(mesh));
}

// Triangle 1770 from the projected cat project. Float local coordinates are
// authoritative; reconstructing this edge point as Vec3f changes w0 from zero
// to -0.0001057836 and formerly rejected a valid atlas-padding sample.
TriangleMesh precision_regression_triangle()
{
    indexed_triangle_set mesh;
    mesh.vertices = {
        Vec3f(5.7683253288269043f, -9.3320789337158203f, 5.3035922050476074f),
        Vec3f(5.7240643501281738f, -9.3904342651367188f, 5.262333869934082f),
        Vec3f(5.9084858894348145f, -9.1455221176147461f, 5.4218087196350098f)
    };
    mesh.indices = {Vec3i32(0, 1, 2)};
    return TriangleMesh(std::move(mesh));
}

SurfaceTriangleUv precision_regression_uv()
{
    SurfaceTriangleUv uv;
    uv.valid = 1;
    uv.uv = {
        Vec2f(0.14066193997859955f, 0.99895578622817993f),
        Vec2f(0.1390380859375f, 0.9989013671875f),
        Vec2f(0.14571742713451385f, 0.9989013671875f)
    };
    return uv;
}

Vec3d precision_regression_weights()
{
    return Vec3d(0.0, 0.96344839740944088, 0.036551602590559139);
}

ImageTextureData coverage_texture()
{
    ImageTextureData image;
    image.image.width = 2;
    image.image.height = 1;
    image.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    image.image.pixels_rgba = {255, 0, 0, 255, 0, 0, 0, 0};
    SurfaceTriangleUv uv;
    uv.valid = 1;
    uv.uv = {Vec2f(0.5f, 0.5f), Vec2f(0.5f, 0.5f), Vec2f(0.5f, 0.5f)};
    image.triangle_uvs = {uv};
    return image;
}
}

TEST_CASE("Object texture targets distinguish physical, mixed and recipe IDs", "[texture_mapping][target_color]")
{
    MixedFilamentManager mixed;
    MixedFilament entry;
    entry.enabled = true;
    entry.component_a = 1;
    entry.component_b = 2;
    entry.display_color = "#804020";
    mixed.mixed_filaments().push_back(entry);
    const std::vector<std::string> colors {"#FF0000", "#0000FF"};
    REQUIRE(resolve_texture_mapping_target_color(1, mixed, colors));
    const auto target = resolve_texture_mapping_target_color(3, mixed, colors);
    REQUIRE(target);
    CHECK((*target)[0] == Approx(128.f / 255.f));
    CHECK((*target)[1] == Approx(64.f / 255.f));
    CHECK_FALSE(resolve_texture_mapping_target_color(0, mixed, colors));
    CHECK_FALSE(resolve_texture_mapping_target_color(4, mixed, colors));
    mixed.mixed_filaments().front().enabled = false;
    CHECK_FALSE(resolve_texture_mapping_target_color(3, mixed, colors));
}

TEST_CASE("Image coverage is composed over painted targets without transparent-edge darkening", "[texture_mapping][target_color]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->config.set_key_value("extruder", new ConfigOptionInt(1));
    ModelVolume *volume = object->add_volume(target_triangle());
    TriangleSelector paint(volume->mesh());
    paint.set_facet(0, EnforcerBlockerType(2));
    REQUIRE(volume->mmu_segmentation_facets.set(paint));
    REQUIRE(volume->surface_color_data.replace_image_texture(coverage_texture(), volume->mesh().its));
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#00FF00", "#0000FF"};
    TextureMappingTargetColorResolver resolver(*object, *volume, mixed, colors);
    REQUIRE(resolver.valid());
    const auto underlay = resolver.sample_underlay(0, Vec3f::Zero());
    REQUIRE(underlay.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(underlay.rgb[2] == Approx(1.f));
    const auto result = resolver.sample(0, Vec3f::Zero());
    REQUIRE(result.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(result.rgb[0] == Approx(0.5f));
    CHECK(result.rgb[1] == Approx(0.f));
    CHECK(result.rgb[2] == Approx(0.5f));

    // Workers own an immutable snapshot even after the editable model changes.
    volume->surface_color_data.clear();
    volume->mmu_segmentation_facets.reset();
    object->config.set_key_value("extruder", new ConfigOptionInt(2));
    CHECK(resolver.sample(0, Vec3f::Zero()).rgb == result.rgb);
    TextureMappingTargetColorResolver changed(*object, *volume, mixed, colors);
    REQUIRE(changed.valid());
    CHECK(changed.sample(0, Vec3f::Zero()).rgb[2] == Approx(1.f));
}

TEST_CASE("Texture target painting preserves subdivisions and rejects invalid semantic IDs", "[texture_mapping][target_color]")
{
    Model model;
    ModelObject *object = model.add_object();
    ModelVolume *volume = object->add_volume(target_triangle());
    // Four-way split, descending children: blue, red, blue, generic red.
    volume->mmu_segmentation_facets.set_triangle_from_string(0, "08483");
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#FF0000", "#0000FF"};
    TextureMappingTargetColorResolver resolver(*object, *volume, mixed, colors);
    REQUIRE(resolver.valid());
    REQUIRE(resolver.painted_targets());
    std::vector<RgbaFacetLeafTriangle> leaves;
    REQUIRE(expand_rgba_facets_to_leaf_triangles(*resolver.painted_targets(), volume->mesh().its, leaves));
    REQUIRE(leaves.size() == 4);
    size_t blue_count = 0;
    for (const auto &leaf : leaves) {
        const auto color = resolver.sample_underlay(0, (leaf.vertices[0] + leaf.vertices[1] + leaf.vertices[2]) / 3.f);
        REQUIRE(color.outcome == TextureMappingSampleOutcome::Hit);
        if (color.rgb[2] > 0.9f) ++blue_count;
    }
    CHECK(blue_count == 2);
    volume->mmu_segmentation_facets.reset();
    // State 3 is a recipe/unknown ID here, not a physical array index.
    volume->mmu_segmentation_facets.set_triangle_from_string(0, "0C");
    CHECK_FALSE(TextureMappingTargetColorResolver(*object, *volume, mixed, colors).valid());
}

TEST_CASE("New coverage projection retains transparency while legacy projection stays opaque", "[texture_mapping][projection]")
{
    RgbaRaster image;
    image.width = image.height = 1;
    image.pixels_rgba = {255, 0, 0, 128};
    const TriangleMesh mesh = target_triangle();
    ImageProjectionAtlasParameters parameters;
    parameters.atlas_size = 32;
    parameters.atlas_pixel_budget = 32 * 32;
    parameters.projection.view_projection = Matrix4d::Identity();
    parameters.projection.viewport_xywh = {{0, 0, 128, 128}};
    parameters.projection.camera_forward_world = Vec3d(0, 0, -1);
    parameters.projection.overlay.left_px = 40;
    parameters.projection.overlay.top_px = 40;
    parameters.projection.overlay.width_px = 48;
    parameters.projection.overlay.height_px = 48;
    parameters.projection.background_rgba = 0x0000FFFFu;
    parameters.occlusion_enabled = false;
    const auto legacy = project_rgba_raster_to_atlas(image, mesh.its, parameters);
    REQUIRE(legacy.succeeded());
    CHECK(legacy.texture.image.alpha_mode == RgbaRasterAlphaMode::Opaque);
    for (size_t offset = 3; offset < legacy.texture.image.pixels_rgba.size(); offset += 4)
        CHECK(legacy.texture.image.pixels_rgba[offset] == 255);
    parameters.preserve_source_coverage = true;
    const auto coverage = project_rgba_raster_to_atlas(image, mesh.its, parameters);
    REQUIRE(coverage.succeeded());
    CHECK(coverage.texture.image.alpha_mode == RgbaRasterAlphaMode::Straight);
    size_t transparent = 0, covered = 0;
    for (size_t offset = 0; offset < coverage.texture.image.pixels_rgba.size(); offset += 4) {
        const auto &bytes = coverage.texture.image.pixels_rgba;
        if (bytes[offset + 3] == 0) ++transparent;
        else {
            ++covered;
            CHECK(bytes[offset] == 255);
            CHECK(bytes[offset + 2] == 0);
            CHECK(bytes[offset + 3] == 128);
        }
    }
    CHECK(transparent > 0);
    CHECK(covered > 0);
}
TEST_CASE("Projected image opacity composes once over material and painted targets", "[texture_mapping][target_color][projection][opacity]")
{
    struct OpacityCase {
        uint8_t source_alpha;
        double opacity;
        uint8_t effective_alpha;
        uint8_t opaque_blue;
    };
    const std::array<OpacityCase, 6> cases {{
        {255, 0.0, 0, 255}, {255, 0.5, 128, 128}, {255, 1.0, 255, 0},
        {128, 0.0, 0, 255}, {128, 0.5, 64, 191}, {128, 1.0, 128, 127}
    }};
    const std::vector<std::string> colors {"#0000FF", "#00FF00"};
    MixedFilamentManager mixed;
    for (const bool coverage : {false, true}) {
        for (const bool painted : {false, true}) {
            for (const OpacityCase &entry : cases) {
                CAPTURE(coverage, painted, entry.source_alpha, entry.opacity);
                Model model;
                ModelObject *object = model.add_object();
                object->config.set_key_value("extruder", new ConfigOptionInt(painted ? 2 : 1));
                ModelVolume *volume = object->add_volume(target_triangle());
                if (painted) {
                    TriangleSelector paint(volume->mesh());
                    paint.set_facet(0, EnforcerBlockerType(1));
                    REQUIRE(volume->mmu_segmentation_facets.set(paint));
                }
                if (entry.opacity == 0.0) {
                    ImageTextureData previous = coverage_texture();
                    previous.image.pixels_rgba = {255, 0, 0, 255, 255, 0, 0, 255};
                    REQUIRE(volume->surface_color_data.replace_image_texture(previous, volume->mesh().its));
                    TextureMappingTargetColorResolver previous_resolver(*object, *volume, mixed, colors);
                    REQUIRE(previous_resolver.valid());
                    const auto previous_color = previous_resolver.sample_barycentric(0, Vec3d::Constant(1.0 / 3.0));
                    REQUIRE(previous_color.outcome == TextureMappingSampleOutcome::Hit);
                    CHECK((previous_color.rgb == SolverColorRGB{{1.f, 0.f, 0.f}}));
                }
                RgbaRaster image;
                image.width = image.height = 1;
                image.pixels_rgba = {255, 0, 0, entry.source_alpha};
                ImageProjectionAtlasParameters parameters;
                parameters.atlas_size = 32;
                parameters.atlas_pixel_budget = 32 * 32;
                parameters.preserve_source_coverage = coverage;
                parameters.occlusion_enabled = false;
                parameters.projection.viewport_xywh = {{0, 0, 128, 128}};
                parameters.projection.overlay.width_px = 128;
                parameters.projection.overlay.height_px = 128;
                parameters.projection.background_rgba = 0x0000FFFFu;
                parameters.projection.image_opacity = entry.opacity;
                const auto projected = project_rgba_raster_to_atlas(image, volume->mesh().its, parameters);
                REQUIRE(projected.succeeded());
                REQUIRE(projected.painted_texel_count > 0);
                CHECK(projected.texture.image.alpha_mode == (coverage ?
                    RgbaRasterAlphaMode::Straight : RgbaRasterAlphaMode::Opaque));
                uint8_t maximum_alpha = 0;
                for (size_t offset = 3; offset < projected.texture.image.pixels_rgba.size(); offset += 4)
                    maximum_alpha = std::max(maximum_alpha, projected.texture.image.pixels_rgba[offset]);
                CHECK(maximum_alpha == (coverage ? entry.effective_alpha : 255));
                REQUIRE(volume->surface_color_data.replace_image_texture(projected.texture, volume->mesh().its));
                TextureMappingTargetColorResolver resolver(*object, *volume, mixed, colors);
                REQUIRE(resolver.valid());
                const Vec3d weights = Vec3d::Constant(1.0 / 3.0);
                const auto underlay = resolver.sample_underlay_barycentric(0, weights);
                REQUIRE(underlay.outcome == TextureMappingSampleOutcome::Hit);
                CHECK((underlay.rgb == SolverColorRGB{{0.f, 0.f, 1.f}}));
                const auto color = resolver.sample_barycentric(0, weights);
                REQUIRE(color.outcome == TextureMappingSampleOutcome::Hit);
                CHECK(color.rgb[0] == Approx(float(entry.effective_alpha) / 255.f).margin(1e-6));
                CHECK(color.rgb[1] == Approx(0.f).margin(1e-6));
                // Coverage is blended at sampling time; legacy RGB has already
                // been rounded into opaque bytes over the blue background.
                const float expected_blue = coverage ?
                    float(255 - entry.effective_alpha) / 255.f : float(entry.opaque_blue) / 255.f;
                CHECK(color.rgb[2] == Approx(expected_blue).margin(1e-6));
            }
        }
    }
}

TEST_CASE("Projected image opacity survives a 3MF roundtrip without a second blend", "[texture_mapping][target_color][projection][opacity][3mf]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->name = "projected-opacity-target";
    object->config.set_key_value("extruder", new ConfigOptionInt(1));
    ModelVolume *volume = object->add_volume(target_triangle());
    object->add_instance();
    RgbaRaster image;
    image.width = image.height = 1;
    image.pixels_rgba = {255, 0, 0, 128};
    ImageProjectionAtlasParameters parameters;
    parameters.atlas_size = 32;
    parameters.atlas_pixel_budget = 32 * 32;
    parameters.preserve_source_coverage = true;
    parameters.occlusion_enabled = false;
    parameters.projection.viewport_xywh = {{0, 0, 128, 128}};
    parameters.projection.overlay.width_px = 128;
    parameters.projection.overlay.height_px = 128;
    parameters.projection.image_opacity = 0.5;
    const auto projected = project_rgba_raster_to_atlas(image, volume->mesh().its, parameters);
    REQUIRE(projected.succeeded());
    REQUIRE(volume->surface_color_data.replace_image_texture(projected.texture, volume->mesh().its));
    const boost::filesystem::path path = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("creality-projected-opacity-%%%%-%%%%.3mf");
    const std::string filename = path.string();
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    StoreParams store;
    store.path = filename.c_str();
    store.model = &model;
    store.config = &config;
    store.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence;
    REQUIRE(store_bbs_3mf(store));
    Model reopened_model;
    DynamicPrintConfig reopened_config;
    ConfigSubstitutionContext substitutions {ForwardCompatibilitySubstitutionRule::Disable};
    PlateDataPtrs plates;
    std::vector<Preset *> presets;
    bool is_bbl = false;
    Semver version;
    const bool loaded = load_bbs_3mf(filename.c_str(), &reopened_config, &substitutions,
        &reopened_model, &plates, &presets, &is_bbl, &version, nullptr,
        LoadStrategy::LoadModel | LoadStrategy::LoadConfig);
    boost::filesystem::remove(path);
    REQUIRE(loaded);
    REQUIRE(reopened_model.objects.size() == 1);
    const ModelObject *reopened_object = reopened_model.objects.front();
    REQUIRE(reopened_object->volumes.size() == 1);
    const ModelVolume *reopened_volume = reopened_object->volumes.front();
    const ImageTextureData *texture = reopened_volume->surface_color_data.image_texture();
    REQUIRE(texture);
    CHECK(texture->image.alpha_mode == RgbaRasterAlphaMode::Straight);
    CHECK(texture->image.pixels_rgba == projected.texture.image.pixels_rgba);
    CHECK(texture->triangle_uvs == projected.texture.triangle_uvs);
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#0000FF"};
    TextureMappingTargetColorResolver resolver(*reopened_object, *reopened_volume, mixed, colors);
    REQUIRE(resolver.valid());
    const auto color = resolver.sample_barycentric(0, Vec3d::Constant(1.0 / 3.0));
    REQUIRE(color.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(color.rgb[0] == Approx(64.f / 255.f).margin(1e-6));
    CHECK(color.rgb[1] == Approx(0.f).margin(1e-6));
    CHECK(color.rgb[2] == Approx(191.f / 255.f).margin(1e-6));
}

TEST_CASE("Untextured objects inherit material targets and switch physical and virtual colors", "[texture_mapping][target_color]")
{
    Model model;
    ModelObject *object = model.add_object();
    ModelVolume *volume = object->add_volume(target_triangle());
    object->config.set_key_value("extruder", new ConfigOptionInt(0));
    volume->config.set_key_value("extruder", new ConfigOptionInt(0));
    MixedFilamentManager mixed;
    MixedFilament entry;
    entry.enabled = true;
    entry.component_a = 1;
    entry.component_b = 2;
    entry.display_color = "#804020";
    mixed.mixed_filaments().push_back(entry);
    const std::vector<std::string> colors {"#FF0000", "#0000FF"};
    TextureMappingTargetColorResolver inherited(*object, *volume, mixed, colors, 2);
    REQUIRE(inherited.valid());
    CHECK(inherited.sample(0, Vec3f::Zero()).rgb[2] == Approx(1.f));
    object->config.set_key_value("extruder", new ConfigOptionInt(3));
    TextureMappingTargetColorResolver virtual_base(*object, *volume, mixed, colors, 2);
    REQUIRE(virtual_base.valid());
    CHECK(virtual_base.sample(0, Vec3f::Zero()).rgb[0] == Approx(128.f / 255.f));
    object->config.set_key_value("extruder", new ConfigOptionInt(1));
    TextureMappingTargetColorResolver physical_base(*object, *volume, mixed, colors, 2);
    REQUIRE(physical_base.valid());
    CHECK(physical_base.sample(0, Vec3f::Zero()).rgb[0] == Approx(1.f));
    CHECK(virtual_base.sample(0, Vec3f::Zero()).rgb[0] == Approx(128.f / 255.f));

    volume->config.set_key_value("extruder", new ConfigOptionInt(2));
    ModelMaterial *material = model.add_material("target-material");
    material->config.set_key_value("extruder", new ConfigOptionInt(3));
    volume->set_material_id("target-material");
    CHECK(resolve_texture_mapping_base_runtime_id(*object, *volume, 1) == 3);
    TextureMappingTargetColorResolver material_base(*object, *volume, mixed, colors);
    REQUIRE(material_base.valid());
    CHECK(material_base.sample(0, Vec3f::Zero()).rgb[1] == Approx(64.f / 255.f));
    TriangleSelector paint(volume->mesh());
    paint.set_facet(0, EnforcerBlockerType(1));
    REQUIRE(volume->mmu_segmentation_facets.set(paint));
    TextureMappingTargetColorResolver painted(*object, *volume, mixed, colors);
    REQUIRE(painted.valid());
    CHECK(painted.sample(0, Vec3f::Zero()).rgb[0] == Approx(1.f));
    paint.set_facet(0, EnforcerBlockerType(3));
    REQUIRE(volume->mmu_segmentation_facets.set(paint));
    TextureMappingTargetColorResolver virtual_paint(*object, *volume, mixed, colors);
    REQUIRE(virtual_paint.valid());
    CHECK(virtual_paint.sample(0, Vec3f::Zero()).rgb[0] == Approx(128.f / 255.f));
}

TEST_CASE("Coverage texture alpha and object assignment survive a 3MF roundtrip", "[texture_mapping][target_color][3mf]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->name = "coverage-target";
    object->config.set_key_value("wall_filament", new ConfigOptionInt(3));
    ModelVolume *volume = object->add_volume(make_cube(20, 20, 4));
    object->add_instance();
    ImageTextureData texture = coverage_texture();
    texture.uv_map_generator_version = 1;
    texture.triangle_uvs.resize(volume->mesh().its.indices.size(), texture.triangle_uvs.front());
    REQUIRE(volume->surface_color_data.replace_image_texture(texture, volume->mesh().its));
    const boost::filesystem::path path = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("creality-target-coverage-%%%%-%%%%.3mf");
    const std::string filename = path.string();
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    StoreParams store;
    store.path = filename.c_str();
    store.model = &model;
    store.config = &config;
    store.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence;
    REQUIRE(store_bbs_3mf(store));
    Model reopened_model;
    DynamicPrintConfig reopened_config;
    ConfigSubstitutionContext substitutions {ForwardCompatibilitySubstitutionRule::Disable};
    PlateDataPtrs plates;
    std::vector<Preset *> presets;
    bool is_bbl = false;
    Semver version;
    const bool loaded = load_bbs_3mf(filename.c_str(), &reopened_config, &substitutions,
        &reopened_model, &plates, &presets, &is_bbl, &version, nullptr,
        LoadStrategy::LoadModel | LoadStrategy::LoadConfig);
    boost::filesystem::remove(path);
    REQUIRE(loaded);
    REQUIRE(reopened_model.objects.size() == 1);
    const ModelObject *reopened_object = reopened_model.objects.front();
    REQUIRE(reopened_object->volumes.size() == 1);
    const ImageTextureData *reopened = reopened_object->volumes.front()->surface_color_data.image_texture();
    REQUIRE(reopened);
    CHECK(reopened->image.alpha_mode == RgbaRasterAlphaMode::Straight);
    CHECK(reopened->image.pixels_rgba == texture.image.pixels_rgba);
    CHECK(reopened->triangle_uvs == texture.triangle_uvs);
    REQUIRE(reopened_object->config.option("wall_filament"));
    CHECK(reopened_object->config.option("wall_filament")->getInt() == 3);
}
TEST_CASE("Barycentric texture targets retain exact projected edges and painted boundaries", "[texture_mapping][target_color][precision]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 3);
    // Retain the original float coordinates; automatic centering changes rounding.
    ModelVolume *volume = object->add_volume(precision_regression_triangle(),
        ModelVolumeType::MODEL_PART, false, false);
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#FF0000", "#0000FF", "#00FF00"};
    const Vec3d weights = precision_regression_weights();
    const auto &vertices = volume->mesh().its.vertices;
    const Vec3f rounded_point = (weights[0] * vertices[0].cast<double>() +
        weights[1] * vertices[1].cast<double>() + weights[2] * vertices[2].cast<double>()).cast<float>();
    const Vec3f logged_rounded_point(5.7308053970336914f, -9.3814821243286133f, 5.268162727355957f);
    CHECK((rounded_point.array() == logged_rounded_point.array()).all());
    const Vec3d ab = vertices[1].cast<double>() - vertices[0].cast<double>();
    const Vec3d ac = vertices[2].cast<double>() - vertices[0].cast<double>();
    const Vec3d ap = rounded_point.cast<double>() - vertices[0].cast<double>();
    const Vec3d normal = ab.cross(ac);
    const double recovered_w1 = ap.cross(ac).dot(normal) / normal.squaredNorm();
    const double recovered_w2 = ab.cross(ap).dot(normal) / normal.squaredNorm();
    CHECK(1.0 - recovered_w1 - recovered_w2 < -1e-4);
    CHECK(weights[0] == 0.0);

    TextureMappingTargetColorResolver base(*object, *volume, mixed, colors);
    REQUIRE(base.valid());
    const auto old_point_sample = base.sample(0, logged_rounded_point);
    CHECK(old_point_sample.outcome == TextureMappingSampleOutcome::Error);
    CHECK(old_point_sample.error == TextureMappingSampleError::InvalidQuery);
    const auto base_sample = base.sample_barycentric(0, weights);
    REQUIRE(base_sample.outcome == TextureMappingSampleOutcome::Hit);
    CHECK((base_sample.rgb == SolverColorRGB{{0.f, 1.f, 0.f}}));

    ImageTextureData image;
    image.image.width = 4096;
    image.image.height = 1;
    image.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    image.image.pixels_rgba.resize(4096 * 4, 0);
    // The logged edge weights address horizontal texel 570 using the actual UVs.
    image.image.pixels_rgba[570 * 4] = 255;
    image.image.pixels_rgba[570 * 4 + 3] = 128;
    image.sampling.filter = SurfaceTextureFilterMode::Nearest;
    image.sampling.uv_origin = SurfaceUvOrigin::BottomLeft;
    image.triangle_uvs = {precision_regression_uv()};
    image.uv_map_generator_version = 1;
    const ImageTextureData original_image = image;
    REQUIRE(volume->surface_color_data.replace_image_texture(image, volume->mesh().its));
    TextureMappingTargetColorResolver textured(*object, *volume, mixed, colors);
    REQUIRE(textured.valid());
    const auto image_sample = textured.sample_barycentric(0, weights);
    REQUIRE(image_sample.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(image_sample.rgb[0] == Approx(128.f / 255.f));
    CHECK(image_sample.rgb[1] == Approx(127.f / 255.f));
    CHECK(image_sample.rgb[2] == Approx(0.f));

    // Descending four-way children are blue, red, blue, inherited green.
    volume->mmu_segmentation_facets.set_triangle_from_string(0, "08483");
    const auto paint_timestamp = volume->mmu_segmentation_facets.timestamp();
    TextureMappingTargetColorResolver painted(*object, *volume, mixed, colors);
    REQUIRE(painted.valid());
    const auto painted_edge = painted.sample_underlay_barycentric(0, weights);
    REQUIRE(painted_edge.outcome == TextureMappingSampleOutcome::Hit);
    CHECK((painted_edge.rgb == SolverColorRGB{{0.f, 0.f, 1.f}}));
    const auto composited_edge = painted.sample_barycentric(0, weights);
    REQUIRE(composited_edge.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(composited_edge.rgb[0] == Approx(128.f / 255.f));
    CHECK(composited_edge.rgb[1] == Approx(0.f));
    CHECK(composited_edge.rgb[2] == Approx(127.f / 255.f));

    // A legal red/blue split edge keeps descending-child first-match behavior.
    const auto boundary = painted.sample_underlay_barycentric(0, Vec3d(.25, .25, .5));
    const auto red_side = painted.sample_underlay_barycentric(0, Vec3d(.24, .24, .52));
    const auto blue_side = painted.sample_underlay_barycentric(0, Vec3d(.26, .26, .48));
    REQUIRE(boundary.outcome == TextureMappingSampleOutcome::Hit);
    REQUIRE(red_side.outcome == TextureMappingSampleOutcome::Hit);
    REQUIRE(blue_side.outcome == TextureMappingSampleOutcome::Hit);
    CHECK((boundary.rgb == SolverColorRGB{{0.f, 0.f, 1.f}}));
    CHECK((red_side.rgb == SolverColorRGB{{1.f, 0.f, 0.f}}));
    CHECK((blue_side.rgb == SolverColorRGB{{0.f, 0.f, 1.f}}));
    const auto inherited = painted.sample_underlay_barycentric(0, Vec3d(.75, .125, .125));
    REQUIRE(inherited.outcome == TextureMappingSampleOutcome::Hit);
    CHECK((inherited.rgb == SolverColorRGB{{0.f, 1.f, 0.f}}));

    const std::array<Vec3d, 3> invalid_weights {{
        Vec3d(-.01, .98, .03), Vec3d(0., .5, .6),
        Vec3d(std::numeric_limits<double>::quiet_NaN(), .5, .5)
    }};
    for (size_t index = 0; index < invalid_weights.size(); ++index) {
        CAPTURE(index);
        const auto rejected = painted.sample_barycentric(0, invalid_weights[index]);
        const auto rejected_underlay = painted.sample_underlay_barycentric(0, invalid_weights[index]);
        CHECK(rejected.outcome == TextureMappingSampleOutcome::Error);
        CHECK(rejected.error == TextureMappingSampleError::InvalidQuery);
        CHECK(rejected_underlay.outcome == TextureMappingSampleOutcome::Error);
        CHECK(rejected_underlay.error == TextureMappingSampleError::InvalidQuery);
    }
    const auto wrong_triangle = painted.sample_barycentric(1, weights);
    CHECK(wrong_triangle.outcome == TextureMappingSampleOutcome::Error);
    CHECK(wrong_triangle.error == TextureMappingSampleError::TriangleOutOfRange);
    REQUIRE(volume->surface_color_data.image_texture());
    CHECK(*volume->surface_color_data.image_texture() == original_image);
    CHECK(volume->mmu_segmentation_facets.timestamp() == paint_timestamp);
}
TEST_CASE("Barycentric raw target sampling preserves controls and masked fallback on narrow triangles", "[texture_mapping][target_color][precision][atlas]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 1);
    // Retain the original float coordinates; automatic centering changes rounding.
    ModelVolume *volume = object->add_volume(precision_regression_triangle(),
        ModelVolumeType::MODEL_PART, false, false);
    RawAtlasInput raw;
    raw.width = 4096;
    raw.height = 1;
    raw.channels = 2;
    raw.channel_semantics = {"C", "M"};
    raw.triangle_uvs = {precision_regression_uv()};
    raw.bytes.resize(raw.width * raw.channels);
    for (size_t pixel = 0; pixel < raw.width; ++pixel) {
        raw.bytes[pixel * 2] = 64;
        raw.bytes[pixel * 2 + 1] = 192;
    }
    REQUIRE(raw.valid());
    const RawAtlasInput original = raw;
    REQUIRE(volume->surface_color_data.replace_raw_atlas(raw, volume->mesh().its));
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#00FF00"};
    TextureMappingTargetColorResolver resolver(*object, *volume, mixed, colors);
    REQUIRE(resolver.valid());
    const Vec3d weights = precision_regression_weights();
    const auto controls = resolver.sample_barycentric(0, weights);
    REQUIRE(controls.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(controls.raw_channels == 2);
    CHECK(controls.raw_weights[0] == Approx(64.f / 255.f));
    CHECK(controls.raw_weights[1] == Approx(192.f / 255.f));
    const auto direct = sample_projected_raw_atlas_barycentric(raw, volume->mesh().its, 0, weights);
    REQUIRE(direct.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(direct.raw_channels == controls.raw_channels);
    CHECK(direct.raw_weights == controls.raw_weights);
    const auto outside = sample_projected_raw_atlas_barycentric(
        raw, volume->mesh().its, 0, Vec3d(-.01, .98, .03));
    CHECK(outside.outcome == TextureMappingSampleOutcome::Error);
    CHECK(outside.error == TextureMappingSampleError::InvalidQuery);
    REQUIRE(volume->surface_color_data.raw_atlas());
    CHECK(*volume->surface_color_data.raw_atlas() == original);

    raw.mask.resize(raw.width, 0);
    REQUIRE(volume->surface_color_data.replace_raw_atlas(raw, volume->mesh().its));
    TextureMappingTargetColorResolver masked(*object, *volume, mixed, colors);
    REQUIRE(masked.valid());
    const auto fallback = masked.sample_barycentric(0, weights);
    REQUIRE(fallback.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(fallback.raw_channels == 0);
    CHECK((fallback.rgb == SolverColorRGB{{0.f, 1.f, 0.f}}));
    // A worker's previous snapshot still resolves the original opaque controls.
    CHECK(resolver.sample_barycentric(0, weights).raw_channels == 2);
}

namespace {

indexed_triangle_set corner_projection_mesh(double apex_fraction, double relative_height, double angle)
{
    indexed_triangle_set mesh;
    const std::array<Vec2d, 3> points {{
        Vec2d(-.8, -.2), Vec2d(.8, -.2),
        Vec2d(-.8 + 1.6 * apex_fraction, -.2 + 1.6 * relative_height)
    }};
    for (const Vec2d &point : points) {
        mesh.vertices.emplace_back(
            float(std::cos(angle) * point.x() - std::sin(angle) * point.y()),
            float(std::sin(angle) * point.x() + std::cos(angle) * point.y()), 0.f);
    }
    mesh.indices = {Vec3i32(0, 1, 2)};
    return mesh;
}

ImageProjectionAtlasParameters corner_projection_parameters(uint32_t atlas_size)
{
    ImageProjectionAtlasParameters parameters;
    parameters.atlas_size = atlas_size;
    parameters.atlas_pixel_budget = size_t(atlas_size) * atlas_size;
    parameters.preserve_source_coverage = true;
    parameters.occlusion_enabled = false;
    parameters.projection.viewport_xywh = {{0, 0, 128, 128}};
    parameters.projection.overlay.width_px = 128;
    parameters.projection.overlay.height_px = 128;
    return parameters;
}

std::vector<Vec3d> corner_projection_sample_weights()
{
    std::vector<Vec3d> weights;
    // The lattice includes every vertex and all three edges, as well as
    // strictly interior points. Near-vertex samples exercise the same four
    // texture taps without relying on the exact boundary convention.
    constexpr int divisions = 24;
    for (int first = 0; first <= divisions; ++first)
        for (int second = 0; second <= divisions - first; ++second)
            weights.emplace_back(double(first) / divisions, double(second) / divisions,
                double(divisions - first - second) / divisions);
    weights.emplace_back(.0001, .0001, .9998);
    weights.emplace_back(.0001, .9998, .0001);
    weights.emplace_back(.9998, .0001, .0001);
    return weights;
}

void check_projected_corner_coverage(uint8_t alpha_byte)
{
    RgbaRaster image;
    image.width = image.height = 1;
    image.pixels_rgba = {255, 0, 0, alpha_byte};
    const RgbaRaster original_image = image;
    const std::array<Vec2d, 3> shapes {{Vec2d(.95, .049), Vec2d(.98, .017), Vec2d(.53, .006)}};
    const auto weights_to_sample = corner_projection_sample_weights();
    for (uint32_t atlas_size : {32u, 64u}) {
        for (const Vec2d &shape : shapes) {
            for (double angle : {0.0, .31, 1.05}) {
                CAPTURE(atlas_size, alpha_byte, angle, shape.x(), shape.y());
                const indexed_triangle_set mesh = corner_projection_mesh(shape.x(), shape.y(), angle);
                // Identity clip transform and a full-viewport overlay keep the
                // entire triangle strictly inside a constant source image.
                const auto projected = project_rgba_raster_to_atlas(
                    image, mesh, corner_projection_parameters(atlas_size));
                REQUIRE(projected.succeeded());
                REQUIRE(projected.texture.image.alpha_mode == RgbaRasterAlphaMode::Straight);
                REQUIRE(projected.texture.triangle_uvs.size() == 1);
                REQUIRE(projected.texture.triangle_uvs.front().valid != 0);
                REQUIRE(projected.texture.sampling.filter == SurfaceTextureFilterMode::Bilinear);

                Model model;
                ModelObject *object = model.add_object();
                object->config.set("extruder", 1);
                ModelVolume *volume = object->add_volume(TriangleMesh(mesh),
                    ModelVolumeType::MODEL_PART, false, false);
                REQUIRE(volume->surface_color_data.replace_image_texture(projected.texture, volume->mesh().its));
                SurfaceColorSourceResolver source(volume->surface_color_data, volume->mesh().its);
                MixedFilamentManager mixed;
                TextureMappingTargetColorResolver target(*object, *volume, mixed, {"#FFFFFF"});
                REQUIRE(source.valid());
                REQUIRE(target.valid());
                const float expected_alpha = float(alpha_byte) / 255.f;
                for (const Vec3d &weights : weights_to_sample) {
                    INFO("barycentric weights: " << weights.transpose());
                    // Both calls use the generated per-face UVs and production
                    // texel-center bilinear filtering, not a test rasterizer.
                    const auto sampled_source = source.sample_rgb_barycentric(0, weights);
                    REQUIRE(sampled_source.has_color());
                    CHECK(sampled_source.alpha == Approx(expected_alpha).margin(2e-6));
                    const auto sampled_target = target.sample_barycentric(0, weights);
                    REQUIRE(sampled_target.outcome == TextureMappingSampleOutcome::Hit);
                    CHECK(sampled_target.rgb[0] == Approx(1.f).margin(2e-6));
                    CHECK(sampled_target.rgb[1] == Approx(1.f - expected_alpha).margin(2e-6));
                    CHECK(sampled_target.rgb[2] == Approx(1.f - expected_alpha).margin(2e-6));
                }
                CHECK(*volume->surface_color_data.image_texture() == projected.texture);
            }
        }
    }
    CHECK(image == original_image);
}

} // namespace

TEST_CASE("Opaque projection covers sharp atlas corners and edges without exposing the target base",
          "[texture_mapping][target_color][projection][atlas_corners]")
{
    check_projected_corner_coverage(255);
}

TEST_CASE("Sharp atlas corner coverage retains source transparency instead of forcing opacity",
          "[texture_mapping][target_color][projection][atlas_corners]")
{
    check_projected_corner_coverage(128);
}

TEST_CASE("Atlas corner padding does not paint through a genuine foreground occluder",
          "[texture_mapping][target_color][projection][atlas_corners]")
{
    RgbaRaster image;
    image.width = image.height = 1;
    image.pixels_rgba = {255, 0, 0, 255};
    const indexed_triangle_set mesh = corner_projection_mesh(.95, .049, .31);
    indexed_triangle_set occluder;
    occluder.vertices = {Vec3f(-1.f, -1.f, -.5f), Vec3f(1.f, -1.f, -.5f),
                        Vec3f(1.f, 1.f, -.5f), Vec3f(-1.f, 1.f, -.5f)};
    occluder.indices = {Vec3i32(0, 1, 2), Vec3i32(0, 2, 3)};
    auto parameters = corner_projection_parameters(32);
    parameters.occlusion_enabled = true;
    parameters.visibility_map_max_dimension = 128;
    parameters.visibility_pixel_budget = 128 * 128;
    // The identity clip transform makes z=-.5 strictly nearer than the
    // target at z=0. The occluder covers the full projection viewport.
    parameters.occluders = {{&mesh, Transform3d::Identity()}, {&occluder, Transform3d::Identity()}};
    const auto hidden = project_rgba_raster_to_atlas(image, mesh, parameters);
    REQUIRE(hidden.succeeded());
    CHECK(hidden.painted_texel_count == 0);
    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 1);
    ModelVolume *volume = object->add_volume(TriangleMesh(mesh), ModelVolumeType::MODEL_PART, false, false);
    REQUIRE(volume->surface_color_data.replace_image_texture(hidden.texture, volume->mesh().its));
    SurfaceColorSourceResolver source(volume->surface_color_data, volume->mesh().its);
    MixedFilamentManager mixed;
    TextureMappingTargetColorResolver target(*object, *volume, mixed, {"#0000FF"});
    REQUIRE(source.valid());
    REQUIRE(target.valid());
    for (const Vec3d &weights : corner_projection_sample_weights()) {
        const auto sampled_source = source.sample_rgb_barycentric(0, weights);
        REQUIRE(sampled_source.has_color());
        CHECK(sampled_source.alpha == Approx(0.f).margin(2e-6));
        const auto sampled_target = target.sample_barycentric(0, weights);
        REQUIRE(sampled_target.outcome == TextureMappingSampleOutcome::Hit);
        CHECK((sampled_target.rgb == SolverColorRGB{{0.f, 0.f, 1.f}}));
    }
}


TEST_CASE("Coarse visibility preserves fully visible rotated sphere surfaces",
          "[texture_mapping][target_color][projection][atlas_corners][visibility]")
{
    // Small, obliquely viewed front-facing triangles need not own a pixel in
    // the coarse depth map. Absence of their key must not mean occlusion.
    const indexed_triangle_set mesh = its_make_sphere(.75, PI / 18);
    RgbaRaster image;
    image.width = image.height = 1;
    image.pixels_rgba = {0, 0, 255, 255};
    auto parameters = corner_projection_parameters(512);
    const Matrix3d view_rotation =
        Eigen::AngleAxisd(.61, Vec3d(.2, .8, .5).normalized()).toRotationMatrix();
    parameters.projection.view_projection.block<3, 3>(0, 0) = view_rotation;
    // Looking towards -view-Z: a larger view-Z is nearer and must have a
    // smaller NDC depth. The radius leaves every surface point inside clip XY.
    parameters.projection.view_projection.row(2) *= -1.;
    parameters.projection.camera_forward_world = view_rotation.transpose() * Vec3d(0, 0, -1);
    parameters.projection.viewport_xywh = {{0, 0, 64, 64}};
    parameters.projection.overlay.width_px = 64;
    parameters.projection.overlay.height_px = 64;
    parameters.visibility_map_max_dimension = 64;
    parameters.visibility_pixel_budget = 64 * 64;
    const auto without_occlusion = project_rgba_raster_to_atlas(image, mesh, parameters);
    REQUIRE(without_occlusion.succeeded());
    parameters.occlusion_enabled = true;
    const auto with_occlusion = project_rgba_raster_to_atlas(image, mesh, parameters);
    REQUIRE(with_occlusion.succeeded());
    CHECK(with_occlusion.texture.triangle_uvs == without_occlusion.texture.triangle_uvs);

    SurfaceColorData without_data, with_data;
    REQUIRE(without_data.replace_image_texture(without_occlusion.texture, mesh));
    REQUIRE(with_data.replace_image_texture(with_occlusion.texture, mesh));
    SurfaceColorSourceResolver without_source(without_data, mesh), with_source(with_data, mesh);
    REQUIRE(without_source.valid());
    REQUIRE(with_source.valid());
    const std::array<Vec3d, 4> interior_weights {{
        Vec3d(1. / 3., 1. / 3., 1. / 3.),
        Vec3d(.6, .2, .2), Vec3d(.2, .6, .2), Vec3d(.2, .2, .6)
    }};
    size_t front_faces = 0;
    for (size_t triangle = 0; triangle < mesh.indices.size(); ++triangle) {
        const auto &indices = mesh.indices[triangle];
        const Vec3d a = mesh.vertices[size_t(indices[0])].cast<double>();
        const Vec3d b = mesh.vertices[size_t(indices[1])].cast<double>();
        const Vec3d c = mesh.vertices[size_t(indices[2])].cast<double>();
        const Vec3d normal = (b - a).cross(c - a).normalized();
        if (normal.dot(parameters.projection.camera_forward_world) >=
            parameters.projection.front_face_max_dot - 1e-6)
            continue;
        ++front_faces;
        for (const Vec3d &weights : interior_weights) {
            INFO("front triangle=" << triangle << " barycentric weights=" << weights.transpose());
            const Vec3d point = weights[0] * a + weights[1] * b + weights[2] * c;
            const Vec4d clip = parameters.projection.view_projection * Vec4d(point.x(), point.y(), point.z(), 1.);
            REQUIRE(clip.head<3>().cwiseAbs().maxCoeff() < 1.);
            const auto expected = without_source.sample_rgb_barycentric(triangle, weights);
            const auto actual = with_source.sample_rgb_barycentric(triangle, weights);
            REQUIRE(expected.has_color());
            REQUIRE(actual.has_color());
            CHECK(expected.alpha == Approx(1.f).margin(2e-6));
            CHECK(actual.alpha == Approx(expected.alpha).margin(2e-6));
            CHECK(actual.rgb.x() == Approx(expected.rgb.x()).margin(2e-6));
            CHECK(actual.rgb.y() == Approx(expected.rgb.y()).margin(2e-6));
            CHECK(actual.rgb.z() == Approx(expected.rgb.z()).margin(2e-6));
        }
    }
    CHECK(front_faces > mesh.indices.size() / 3);
}


TEST_CASE("Export target caches retain exact barycentric image coverage and painted boundaries",
          "[texture_mapping][target_color][cross-layer-cache]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 3);
    ModelVolume *volume = object->add_volume(precision_regression_triangle(),
        ModelVolumeType::MODEL_PART, false, false);
    volume->mmu_segmentation_facets.set_triangle_from_string(0, "08483");
    ImageTextureData image;
    image.image.width = 4096;
    image.image.height = 1;
    image.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    image.image.pixels_rgba.resize(image.image.width * 4);
    for (size_t pixel = 0; pixel < image.image.width; ++pixel) {
        image.image.pixels_rgba[pixel * 4 + 1] = 255;
        image.image.pixels_rgba[pixel * 4 + 3] = 64;
    }
    image.image.pixels_rgba[570 * 4] = 255;
    image.image.pixels_rgba[570 * 4 + 1] = 0;
    image.image.pixels_rgba[570 * 4 + 3] = 128;
    image.sampling.filter = SurfaceTextureFilterMode::Nearest;
    image.sampling.uv_origin = SurfaceUvOrigin::BottomLeft;
    image.triangle_uvs = {precision_regression_uv()};
    image.uv_map_generator_version = 1;
    const auto original_image = image;
    REQUIRE(volume->surface_color_data.replace_image_texture(image, volume->mesh().its));
    const auto paint_timestamp = volume->mmu_segmentation_facets.timestamp();
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#FF0000", "#0000FF", "#00FF00"};
    TextureMappingTargetColorResolver direct(*object, *volume, mixed, colors);
    REQUIRE(direct.valid());
    TextureMappingTargetColorResolverCache cache;
    REQUIRE(cache.size() == 0);
    const auto cached = cache.resolve(*object, *volume, mixed, colors);
    REQUIRE(cached);
    REQUIRE(cached->valid());
    CHECK(cache.size() == 1);
    CHECK(cache.resolve(*object, *volume, mixed, colors) == cached);
    CHECK(cache.size() == 1);
    std::vector<Vec3d> queries {precision_regression_weights(), Vec3d(.25, .25, .5),
                              Vec3d(.24, .24, .52), Vec3d(.26, .26, .48)};
    for (int i = 0; i <= 4; ++i)
        for (int j = 0; j <= 4 - i; ++j)
            queries.emplace_back(double(i) / 4., double(j) / 4., double(4 - i - j) / 4.);
    queries.emplace_back(-.01, .98, .03);
    queries.emplace_back(0., .5, .6);
    queries.emplace_back(std::numeric_limits<double>::quiet_NaN(), .5, .5);
    const auto require_same = [](const TextureMappingRgbSampleResult &actual,
                                 const TextureMappingRgbSampleResult &expected) {
        REQUIRE(actual.outcome == expected.outcome);
        CHECK(actual.error == expected.error);
        CHECK(actual.raw_channels == expected.raw_channels);
        CHECK(actual.component_channels == expected.component_channels);
        for (size_t channel = 0; channel < actual.rgb.size(); ++channel)
            CHECK(actual.rgb[channel] == Approx(expected.rgb[channel]).margin(1e-7));
        CHECK(actual.raw_weights == expected.raw_weights);
        CHECK(actual.component_weights == expected.component_weights);
    };
    for (size_t index = 0; index < queries.size(); ++index) {
        CAPTURE(index);
        require_same(cached->sample_barycentric(0, queries[index]),
                     direct.sample_barycentric(0, queries[index]));
        require_same(cached->sample_underlay_barycentric(0, queries[index]),
                     direct.sample_underlay_barycentric(0, queries[index]));
    }
    require_same(cached->sample_barycentric(1, precision_regression_weights()),
                 direct.sample_barycentric(1, precision_regression_weights()));
    const auto edge = cached->sample_barycentric(0, precision_regression_weights());
    REQUIRE(edge.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(edge.rgb[0] == Approx(128.f / 255.f));
    CHECK(edge.rgb[1] == Approx(0.f));
    CHECK(edge.rgb[2] == Approx(127.f / 255.f));
    const auto red = cached->sample_underlay_barycentric(0, Vec3d(.24, .24, .52));
    const auto blue = cached->sample_underlay_barycentric(0, Vec3d(.26, .26, .48));
    CHECK((red.rgb == SolverColorRGB{{1.f, 0.f, 0.f}}));
    CHECK((blue.rgb == SolverColorRGB{{0.f, 0.f, 1.f}}));
    REQUIRE(volume->surface_color_data.image_texture());
    CHECK(*volume->surface_color_data.image_texture() == original_image);
    CHECK(volume->mmu_segmentation_facets.timestamp() == paint_timestamp);

    // An export cache assumes immutable model/config input. A fresh export or
    // explicit clear is the boundary for edits, including a physical palette.
    cache.clear();
    CHECK(cache.size() == 0);
    volume->surface_color_data.clear();
    volume->mmu_segmentation_facets.reset();
    object->config.set("extruder", 1);
    const std::vector<std::string> changed_colors {"#FFFF00", "#FF00FF", "#00FFFF"};
    TextureMappingTargetColorResolverCache next_export;
    const auto changed = next_export.resolve(*object, *volume, mixed, changed_colors);
    const auto cleared = cache.resolve(*object, *volume, mixed, changed_colors);
    REQUIRE(changed); REQUIRE(cleared);
    REQUIRE(changed->valid()); REQUIRE(cleared->valid());
    const auto changed_edge = changed->sample_barycentric(0, precision_regression_weights());
    REQUIRE(changed_edge.outcome == TextureMappingSampleOutcome::Hit);
    CHECK((changed_edge.rgb == SolverColorRGB{{1.f, 1.f, 0.f}}));
    require_same(cleared->sample_barycentric(0, precision_regression_weights()), changed_edge);
    // Clearing or reusing caches cannot mutate an earlier worker snapshot.
    require_same(cached->sample_barycentric(0, precision_regression_weights()), edge);
    require_same(cached->sample_underlay_barycentric(0, Vec3d(.26, .26, .48)), blue);
}


TEST_CASE("Regional targets replace MMU NONE without baking region colors into the paint tree",
          "[texture_mapping][target_color][region_colors]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->config.set_key_value("extruder", new ConfigOptionInt(1));
    ModelVolume *volume = object->add_volume(target_triangle());
    // Descending leaves: blue, explicit red, blue, NONE inheriting the base.
    volume->mmu_segmentation_facets.set_triangle_from_string(0, "08483");
    REQUIRE(volume->surface_color_data.replace_image_texture(coverage_texture(), volume->mesh().its));
    MixedFilamentManager mixed;
    const std::vector<std::string> colors { "#FF0000", "#0000FF" };
    TextureMappingTargetColorResolver resolver(*object, *volume, mixed, colors);
    REQUIRE(resolver.valid());
    REQUIRE(resolver.painted_targets());
    std::vector<RgbaFacetLeafTriangle> leaves;
    REQUIRE(expand_rgba_facets_to_leaf_triangles(*resolver.painted_targets(), volume->mesh().its, leaves));
    REQUIRE(leaves.size() == 4);
    const SolverColorRGB regional_green {{ 0.f, 1.f, 0.f }};
    size_t red = 0, blue = 0, inherited = 0;
    for (const auto &leaf : leaves) {
        const Vec3f point = (leaf.vertices[0] + leaf.vertices[1] + leaf.vertices[2]) / 3.f;
        const double c = double(point.y()) + 0.5;
        const double b = double(point.x()) + 0.5 - 0.5 * c;
        const Vec3d weights(1.0 - b - c, b, c);
        const auto underlay = resolver.sample_underlay_barycentric(0, weights, regional_green);
        REQUIRE(underlay.outcome == TextureMappingSampleOutcome::Hit);
        CHECK(resolver.sample_underlay(0, point, regional_green).rgb == underlay.rgb);
        if (underlay.rgb[1] > 0.9f) ++inherited;
        else if (underlay.rgb[2] > 0.9f) ++blue;
        else if (underlay.rgb[0] > 0.9f) ++red;
        const auto composed = resolver.sample_barycentric(0, weights, regional_green);
        REQUIRE(composed.outcome == TextureMappingSampleOutcome::Hit);
        CHECK(composed.rgb[0] == Approx(0.5f + 0.5f * underlay.rgb[0]));
        CHECK(composed.rgb[1] == Approx(0.5f * underlay.rgb[1]));
        CHECK(composed.rgb[2] == Approx(0.5f * underlay.rgb[2]));
        CHECK(resolver.sample(0, point, regional_green).rgb == composed.rgb);
        // Legacy facet preview remains opaque and retains its original root base.
        CHECK((leaf.rgba & 255u) == 255u);
        CHECK(resolver.sample_underlay_barycentric(0, weights).rgb[1] == Approx(0.f));
    }
    CHECK(red == 1);
    CHECK(blue == 2);
    CHECK(inherited == 1);
    CHECK(resolver.base_rgb() == resolve_texture_mapping_target_color(1, mixed, colors));
    SolverColorRGB invalid = regional_green;
    invalid[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(resolver.sample_barycentric(0, Vec3d(1., 0., 0.), invalid).outcome == TextureMappingSampleOutcome::Error);
    CHECK(volume->surface_color_data.image_texture()->image.pixels_rgba == coverage_texture().image.pixels_rgba);
}

namespace {
TriangleMesh region_target_vertical_triangle()
{
    indexed_triangle_set mesh;
    mesh.vertices = { Vec3f(-4.f, 0.f, 0.f), Vec3f(4.f, 0.f, 0.f), Vec3f(0.f, 0.f, 10.f) };
    mesh.indices = { Vec3i32(0, 1, 2) };
    return TriangleMesh(std::move(mesh));
}
TriangleMesh centered_region_modifier()
{
    TriangleMesh mesh(its_make_cube(2., 2., 2.));
    mesh.translate(-1., -1., -1.);
    return mesh;
}
void require_region_rgb(const TextureMappingRegionBaseSnapshot &snapshot, const Vec3d &point,
                        const SolverColorRGB &expected)
{
    const auto result = snapshot.sample(point);
    REQUIRE(result.outcome == TextureMappingSampleOutcome::Hit);
    for (size_t channel = 0; channel < 3; ++channel)
        CHECK(result.rgb[channel] == Approx(expected[channel]));
}
}

TEST_CASE("Regional height colors use the selected instance height and ordinary overlapping range priority",
          "[texture_mapping][target_color][region_colors]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->config.set_key_value("extruder", new ConfigOptionInt(1));
    ModelVolume *volume = object->add_volume(region_target_vertical_triangle(), ModelVolumeType::MODEL_PART, false, false);
    volume->config.set_key_value("extruder", new ConfigOptionInt(2));
    ModelMaterial *material = model.add_material("regional-base-material");
    material->config.set_key_value("extruder", new ConfigOptionInt(3));
    volume->set_material_id("regional-base-material");
    volume->set_offset(Vec3d(0., 0., 0.5));
    ModelInstance *scaled = object->add_instance();
    scaled->set_scaling_factor(Vec3d(1., 1., 2.));
    scaled->set_offset(Vec3d(123., 456., 1.));
    object->layer_config_ranges[{2., 4.}].set_key_value("extruder", new ConfigOptionInt(1));
    // The first range owns [3,4); this overlapping range starts effectively at4.
    object->layer_config_ranges[{3., 5.}].set_key_value("extruder", new ConfigOptionInt(2));
    object->layer_config_ranges[{7., 8.}].set_key_value("extruder", new ConfigOptionInt(0));
    MixedFilamentManager mixed;
    const std::vector<std::string> colors { "#FF0000", "#0000FF", "#00FF00" };
    const SolverColorRGB red {{1.f, 0.f, 0.f}}, blue {{0.f, 0.f, 1.f}}, green {{0.f, 1.f, 0.f}};
    TextureMappingRegionBaseSnapshot snapshot(*object, *volume, mixed, colors, 1, scaled);
    REQUIRE(snapshot.valid());
    REQUIRE(snapshot.has_overrides());
    CHECK(snapshot.base_rgb() == resolve_texture_mapping_target_color(3, mixed, colors));
    CHECK(snapshot.signature() == TextureMappingRegionBaseSnapshot::signature_for(*object, *volume, mixed, colors, 1, scaled));
    // printZ = 2 * (meshZ + .5) + 1; continuous boundaries choose the next range.
    require_region_rgb(snapshot, Vec3d(0., 0., 0.), red);
    require_region_rgb(snapshot, Vec3d(0., 0., .999999), red);
    require_region_rgb(snapshot, Vec3d(0., 0., 1.), blue);
    require_region_rgb(snapshot, Vec3d(0., 0., 1.5), green);
    require_region_rgb(snapshot, Vec3d(0., 0., 2.75), green); // a true gap
    require_region_rgb(snapshot, Vec3d(0., 0., 3.), green); // extruder=0 inherits
    ModelInstance *rotated = object->add_instance();
    rotated->set_rotation(Vec3d(0., PI / 2., 0.));
    rotated->set_offset(Vec3d(0., 0., 3.));
    TextureMappingRegionBaseSnapshot other_instance(*object, *volume, mixed, colors, 1, rotated);
    REQUIRE(other_instance.valid());
    CHECK(other_instance.signature() != snapshot.signature());
    require_region_rgb(other_instance, Vec3d(0., 0., 1.), red);
    require_region_rgb(other_instance, Vec3d(-1.5, 0., 1.), blue);
    require_region_rgb(other_instance, Vec3d(1.5, 0., 1.), green);
    const auto frozen = snapshot;
    object->layer_config_ranges.clear();
    scaled->set_offset(Vec3d(0., 0., 100.));
    CHECK(snapshot.signature() != TextureMappingRegionBaseSnapshot::signature_for(*object, *volume, mixed, colors, 1, scaled));
    require_region_rgb(frozen, Vec3d(0., 0., 1.), blue);
    CHECK(snapshot.sample(Vec3d(std::numeric_limits<double>::infinity(), 0., 0.)).outcome == TextureMappingSampleOutcome::Error);
}

TEST_CASE("Regional modifier colors cover large face interiors with exact containment and immutable material priority",
          "[texture_mapping][target_color][region_colors]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->config.set_key_value("extruder", new ConfigOptionInt(1));
    ModelVolume *volume = object->add_volume(region_target_vertical_triangle(), ModelVolumeType::MODEL_PART, false, false);
    // Test queries below are mesh-local authored coordinates, not the centered
    // coordinates produced by add_volume's ordinary import convenience path.
    REQUIRE(volume->get_matrix().matrix().isIdentity());
    REQUIRE(volume->mesh().its.vertices[2].z() == Approx(10.f));
    object->layer_config_ranges[{4., 6.}].set_key_value("extruder", new ConfigOptionInt(4));
    ModelVolume *box = object->add_volume(centered_region_modifier(), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    box->set_offset(Vec3d(0., 0., 5.));
    box->config.set_key_value("extruder", new ConfigOptionInt(2));
    ModelVolume *diamond = object->add_volume(centered_region_modifier(), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    diamond->set_offset(Vec3d(0., 0., 5.));
    diamond->set_rotation(Vec3d(0., PI / 4., 0.));
    diamond->config.set_key_value("extruder", new ConfigOptionInt(3));
    ModelMaterial *material = model.add_material("regional-virtual-material");
    material->config.set_key_value("extruder", new ConfigOptionInt(5));
    diamond->set_material_id("regional-virtual-material");
    ModelVolume *negative = object->add_volume(centered_region_modifier(), ModelVolumeType::NEGATIVE_VOLUME, false, false);
    negative->set_offset(Vec3d(0., 0., 5.));
    negative->config.set_key_value("extruder", new ConfigOptionInt(3));
    MixedFilamentManager mixed;
    MixedFilament entry;
    entry.enabled = true;
    entry.component_a = 1;
    entry.component_b = 2;
    entry.display_color = "#804020";
    mixed.mixed_filaments().push_back(entry);
    const std::vector<std::string> colors { "#FF0000", "#0000FF", "#00FF00", "#FFFFFF" };
    const SolverColorRGB red {{1.f, 0.f, 0.f}}, blue {{0.f, 0.f, 1.f}};
    const auto virtual_color = resolve_texture_mapping_target_color(5, mixed, colors);
    REQUIRE(virtual_color);
    TextureMappingRegionBaseSnapshot snapshot(*object, *volume, mixed, colors);
    REQUIRE(snapshot.valid());
    REQUIRE(snapshot.has_overrides());
    // All three original face corners are outside both modifiers. Interior
    // membership must therefore be resolved per point, never per source facet.
    for (const Vec3f &corner : volume->mesh().its.vertices)
        require_region_rgb(snapshot, corner.cast<double>(), red);
    require_region_rgb(snapshot, Vec3d(0., 0., 5.), *virtual_color);
    require_region_rgb(snapshot, Vec3d(0., 0., 6.2), *virtual_color);
    require_region_rgb(snapshot, Vec3d(.95, 0., 5.95), blue);
    // This point is inside the rotated modifier's AABB but outside its mesh.
    require_region_rgb(snapshot, Vec3d(1.2, 0., 6.2), red);
    std::swap(object->volumes[1], object->volumes[2]);
    TextureMappingRegionBaseSnapshot reordered(*object, *volume, mixed, colors);
    REQUIRE(reordered.valid());
    CHECK(reordered.signature() == snapshot.signature());
    require_region_rgb(reordered, Vec3d(0., 0., 5.), *virtual_color);
    const auto frozen = snapshot;
    diamond->set_offset(Vec3d(100., 0., 5.));
    box->set_offset(Vec3d(100., 0., 5.));
    object->layer_config_ranges.clear();
    object->config.set_key_value("extruder", new ConfigOptionInt(3));
    CHECK(snapshot.signature() != TextureMappingRegionBaseSnapshot::signature_for(*object, *volume, mixed, colors));
    TextureMappingRegionBaseSnapshot changed(*object, *volume, mixed, colors);
    REQUIRE(changed.valid());
    require_region_rgb(changed, Vec3d(0., 0., 5.), SolverColorRGB{{0.f, 1.f, 0.f}});
    model.clear_objects();
    require_region_rgb(frozen, Vec3d(0., 0., 5.), *virtual_color);
}


namespace {
void require_spatial_target_same(const TextureMappingRgbSampleResult &actual,
                                 const TextureMappingRgbSampleResult &expected)
{
    REQUIRE(actual.outcome == expected.outcome);
    CHECK(actual.error == expected.error);
    CHECK(actual.rgb == expected.rgb);
    CHECK(actual.raw_channels == expected.raw_channels);
    CHECK(actual.raw_weights == expected.raw_weights);
    CHECK(actual.component_channels == expected.component_channels);
    CHECK(actual.component_weights == expected.component_weights);
}
Vec3d region_triangle_point(const TriangleMesh &mesh, const Vec3d &weights)
{
    const auto &triangle = mesh.its.indices.front();
    return weights.x() * mesh.its.vertices[size_t(triangle[0])].cast<double>() +
        weights.y() * mesh.its.vertices[size_t(triangle[1])].cast<double>() +
        weights.z() * mesh.its.vertices[size_t(triangle[2])].cast<double>();
}
}

TEST_CASE("Lazy spatial targets match eager image alpha and MMU composition at every sampled point",
          "[texture_mapping][target_color][region_colors][spatial-cache]")
{
    const int alpha = GENERATE(-1, 0, 96, 255);
    const bool painted = GENERATE(false, true);
    CAPTURE(alpha, painted);
    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 1);
    ModelVolume *part = object->add_volume(region_target_vertical_triangle(), ModelVolumeType::MODEL_PART, false, false);
    if (painted) part->mmu_segmentation_facets.set_triangle_from_string(0, "08483");
    ModelVolume *modifier = object->add_volume(centered_region_modifier(), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    modifier->set_offset(Vec3d(0., 0., 5.));
    modifier->config.set("extruder", 2);
    object->layer_config_ranges[{4., 6.}].set("extruder", 3);
    ModelInstance *instance = object->add_instance();
    instance->set_offset(Vec3d(0., 0., 100.));
    if (alpha >= 0) {
        auto image = coverage_texture();
        image.image.width = 1;
        image.image.pixels_rgba = {51, 102, 204, static_cast<uint8_t>(alpha)};
        image.sampling.filter = SurfaceTextureFilterMode::Nearest;
        REQUIRE(part->surface_color_data.replace_image_texture(image, part->mesh().its));
    }
    const auto source_timestamp = part->surface_color_data.timestamp();
    const auto paint_timestamp = part->mmu_segmentation_facets.timestamp();
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#FF0000", "#0000FF", "#00FF00"};
    TextureMappingRegionBaseSnapshot snapshot(*object, *part, mixed, colors);
    TextureMappingTargetColorResolver resolver(*object, *part, mixed, colors);
    REQUIRE(snapshot.valid()); REQUIRE(resolver.valid());
    for (int i = 0; i <= 20; ++i)
        for (int j = 0; j <= 20 - i; ++j) {
            const Vec3d weights(double(i) / 20., double(j) / 20., double(20 - i - j) / 20.);
            const Vec3d point = region_triangle_point(part->mesh(), weights);
            const auto regional = snapshot.sample(point);
            REQUIRE(regional.outcome == TextureMappingSampleOutcome::Hit);
            require_spatial_target_same(resolver.sample_barycentric(0, weights, snapshot),
                resolver.sample_barycentric(0, weights, regional.rgb));
            for (double slice_z : {3.999999, 4., 5., 6.}) {
                const auto slicing_base = snapshot.sample_at_print_z(point, slice_z);
                REQUIRE(slicing_base.outcome == TextureMappingSampleOutcome::Hit);
                require_spatial_target_same(resolver.sample_barycentric(0, weights, snapshot, slice_z),
                    resolver.sample_barycentric(0, weights, slicing_base.rgb));
            }
        }
    // The slicer supplies the actual transformed slicing plane, not mesh Z or
    // the first instance's Z. These queries reuse one spatial membership cache.
    CHECK((snapshot.sample(Vec3d(-4., 0., 0.)).rgb == SolverColorRGB{{1.f, 0.f, 0.f}}));
    CHECK((snapshot.sample_at_print_z(Vec3d(-4., 0., 0.), 5.).rgb == SolverColorRGB{{0.f, 1.f, 0.f}}));
    CHECK(resolver.sample_barycentric(0, Vec3d(-.01, .5, .51), snapshot).error == TextureMappingSampleError::InvalidQuery);
    CHECK(resolver.sample_barycentric(1, Vec3d(1., 0., 0.), snapshot).error == TextureMappingSampleError::TriangleOutOfRange);
    CHECK(resolver.sample_barycentric(0, Vec3d(1., 0., 0.), snapshot,
        std::numeric_limits<double>::infinity()).error == TextureMappingSampleError::InvalidQuery);
    object->config.set("extruder", 99);
    TextureMappingRegionBaseSnapshot invalid(*object, *part, mixed, colors);
    CHECK_FALSE(invalid.valid());
    // Even opaque hits cannot bypass the inexpensive ready/source checks.
    CHECK(resolver.sample_barycentric(0, Vec3d(1., 0., 0.), invalid).error == TextureMappingSampleError::InvalidSource);
    CHECK(part->surface_color_data.timestamp() == source_timestamp);
    CHECK(part->mmu_segmentation_facets.timestamp() == paint_timestamp);
}

TEST_CASE("Lazy spatial raw controls retain masks and do not become RGB target solves",
          "[texture_mapping][target_color][region_colors][spatial-cache][atlas]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 1);
    ModelVolume *part = object->add_volume(region_target_vertical_triangle(), ModelVolumeType::MODEL_PART, false, false);
    ModelVolume *modifier = object->add_volume(centered_region_modifier(), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    modifier->set_offset(Vec3d(0., 0., 5.));
    modifier->config.set("extruder", 2);
    RawAtlasInput raw;
    raw.width = raw.height = 1;
    raw.channels = 2;
    raw.channel_semantics = {"C", "M"};
    raw.bytes = {64, 192};
    raw.mask = {255};
    SurfaceTriangleUv uv;
    uv.valid = 1;
    uv.uv = {Vec2f(.5f, .5f), Vec2f(.5f, .5f), Vec2f(.5f, .5f)};
    raw.triangle_uvs = {uv};
    REQUIRE(raw.valid());
    REQUIRE(part->surface_color_data.replace_raw_atlas(raw, part->mesh().its));
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#FF0000", "#0000FF"};
    TextureMappingRegionBaseSnapshot snapshot(*object, *part, mixed, colors);
    TextureMappingTargetColorResolver controls(*object, *part, mixed, colors);
    REQUIRE(snapshot.valid()); REQUIRE(controls.valid());
    const Vec3d weights(.25, .25, .5);
    const auto hit = controls.sample_barycentric(0, weights, snapshot, 5.);
    REQUIRE(hit.outcome == TextureMappingSampleOutcome::Hit);
    REQUIRE(hit.raw_channels == 2);
    CHECK(hit.raw_weights[0] == Approx(64.f / 255.f));
    CHECK(hit.raw_weights[1] == Approx(192.f / 255.f));
    require_spatial_target_same(hit, controls.sample_barycentric(0, weights));
    raw.mask[0] = 0;
    REQUIRE(part->surface_color_data.replace_raw_atlas(raw, part->mesh().its));
    TextureMappingTargetColorResolver masked(*object, *part, mixed, colors);
    REQUIRE(masked.valid());
    const auto fallback = masked.sample_barycentric(0, weights, snapshot, 5.);
    REQUIRE(fallback.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(fallback.raw_channels == 0);
    CHECK((fallback.rgb == SolverColorRGB{{0.f, 0.f, 1.f}}));
    CHECK(controls.sample_barycentric(0, weights, snapshot).raw_channels == 2);
    CHECK(*part->surface_color_data.raw_atlas() == raw);
}

TEST_CASE("Spatial membership memoization is exact for tiny nested modifiers and nonuniform mirrored transforms",
          "[texture_mapping][target_color][region_colors][spatial-cache]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 1);
    TriangleMesh source(its_make_cube(8., 8., 10.));
    source.translate(-4., -4., 0.);
    ModelVolume *part = object->add_volume(std::move(source), ModelVolumeType::MODEL_PART, false, false);
    Transform3d part_transform = Transform3d::Identity();
    part_transform.translate(Vec3d(11., -7., 2.));
    part_transform.rotate(Eigen::AngleAxisd(.31, Vec3d::UnitZ()));
    part_transform.scale(Vec3d(-1.7, .6, 1.2));
    part->set_transformation(part_transform);
    ModelVolume *wide = object->add_volume(centered_region_modifier(), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    Transform3d wide_local = Transform3d::Identity();
    wide_local.translate(Vec3d(-1., 0., 5.));
    wide_local.rotate(Eigen::AngleAxisd(.37, Vec3d::UnitY()));
    wide_local.scale(Vec3d(.8, .5, 2.2));
    wide->set_transformation(part->get_matrix() * wide_local);
    wide->config.set("extruder", 2);
    ModelVolume *tiny = object->add_volume(centered_region_modifier(), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    Transform3d tiny_local = Transform3d::Identity();
    tiny_local.translate(Vec3d(.031, .017, 5.03));
    tiny_local.rotate(Eigen::AngleAxisd(-.22, Vec3d::UnitZ()));
    tiny_local.scale(Vec3d(.006, .008, .009));
    tiny->set_transformation(part->get_matrix() * tiny_local);
    tiny->config.set("extruder", 3);
    object->layer_config_ranges[{4., 6.}].set("extruder", 4);
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#FF0000", "#0000FF", "#FF00FF", "#00FF00"};
    TextureMappingRegionBaseSnapshot cached(*object, *part, mixed, colors);
    TextureMappingRegionBaseSnapshot exact(*object, *part, mixed, colors, 1, nullptr, false);
    REQUIRE(cached.valid()); REQUIRE(exact.valid());
    CHECK(cached.signature() == exact.signature());
    // The nested modifier is much smaller than one memoization cell. All
    // source-face corners miss it; nearby queries in that cell must stay exact.
    const Vec3d center(.031, .017, 5.03);
    CHECK((cached.sample_at_print_z(center, 5.).rgb == SolverColorRGB{{1.f, 0.f, 1.f}}));
    std::vector<Vec3d> queries {center, center + Vec3d(.03, 0., 0.), center - Vec3d(.03, 0., 0.),
        Vec3d(3., 0., 5.), Vec3d(-4., -4., 0.), Vec3d(4., 4., 10.)};
    for (int x = 0; x <= 80; ++x)
        for (int z = 0; z <= 100; ++z)
            queries.emplace_back(-4. + .1 * x, 0., .1 * z);
    for (double epsilon : {-1e-8, 0., 1e-8}) {
        const Vec3d local = tiny->get_matrix().inverse() * (part->get_matrix() * center);
        const Vec3d boundary = part->get_matrix().inverse() * (tiny->get_matrix() * (local + Vec3d(1. + epsilon, 0., 0.)));
        queries.push_back(boundary);
    }
    std::vector<SolverColorRGB> expected;
    expected.reserve(queries.size());
    for (const Vec3d &point : queries) {
        const auto reference = exact.sample(point);
        REQUIRE(reference.outcome == TextureMappingSampleOutcome::Hit);
        expected.push_back(reference.rgb);
        require_spatial_target_same(cached.sample(point), reference);
        require_spatial_target_same(cached.sample_at_print_z(point, 5.), exact.sample_at_print_z(point, 5.));
        require_spatial_target_same(cached.sample_at_print_z(point, 7.), exact.sample_at_print_z(point, 7.));
    }
    // Copies share a logically immutable snapshot and may be queried by an old
    // canceled worker and its replacement concurrently.
    TextureMappingRegionBaseSnapshot cold(*object, *part, mixed, colors);
    REQUIRE(cold.valid());
    const auto shared = cold;
    std::atomic<bool> identical {true};
    std::vector<std::thread> workers;
    for (size_t worker = 0; worker < 4; ++worker)
        workers.emplace_back([&, worker, shared]() {
            for (size_t index = worker; index < queries.size(); index += 4) {
                const auto result = shared.sample(queries[index]);
                if (result.outcome != TextureMappingSampleOutcome::Hit || result.rgb != expected[index])
                    identical.store(false, std::memory_order_relaxed);
            }
        });
    for (auto &worker : workers) worker.join();
    CHECK(identical.load());
    CHECK(cached.sample(Vec3d(std::numeric_limits<double>::infinity(), 0., 0.)).error == TextureMappingSampleError::InvalidQuery);
    CHECK(cached.sample_at_print_z(center, std::numeric_limits<double>::quiet_NaN()).error == TextureMappingSampleError::InvalidQuery);
    require_spatial_target_same(cached.sample_at_print_z(Vec3d(1e150, -1e150, 1e150), 5.),
                                exact.sample_at_print_z(Vec3d(1e150, -1e150, 1e150), 5.));
    const auto old_signature = cached.signature();
    part->set_mesh(region_target_vertical_triangle());
    CHECK(TextureMappingRegionBaseSnapshot::signature_for(*object, *part, mixed, colors) != old_signature);
    model.clear_objects();
    require_spatial_target_same(cached.sample_at_print_z(center, 5.), exact.sample_at_print_z(center, 5.));
}

TEST_CASE("Optional spatial memoization does not reject unused nonfinite mesh vertices",
          "[texture_mapping][target_color][region_colors][spatial-cache]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 1);
    auto source = region_target_vertical_triangle().its;
    source.vertices.emplace_back(std::numeric_limits<float>::quiet_NaN(), 0.f, 0.f);
    ModelVolume *part = object->add_volume(TriangleMesh(std::move(source)), ModelVolumeType::MODEL_PART, false, false);
    ModelVolume *modifier = object->add_volume(centered_region_modifier(), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    modifier->set_offset(Vec3d(0., 0., 5.));
    modifier->config.set("extruder", 2);
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#FF0000", "#0000FF"};
    TextureMappingRegionBaseSnapshot cached(*object, *part, mixed, colors);
    TextureMappingRegionBaseSnapshot exact(*object, *part, mixed, colors, 1, nullptr, false);
    TextureMappingTargetColorResolver resolver(*object, *part, mixed, colors);
    REQUIRE(cached.valid()); REQUIRE(exact.valid()); REQUIRE(resolver.valid());
    for (const Vec3d &point : {Vec3d(0., 0., 5.), Vec3d(2., 0., 5.), Vec3d(0., 0., 4.)})
        require_spatial_target_same(cached.sample(point), exact.sample(point));
    const Vec3d weights(.25, .25, .5);
    const auto base = exact.sample(region_triangle_point(part->mesh(), weights));
    require_spatial_target_same(resolver.sample_barycentric(0, weights, cached),
        resolver.sample_barycentric(0, weights, base.rgb));
}


TEST_CASE("Positive boundary face hints preserve finite cap coverage and the original epsilon",
          "[texture_mapping][target_color][region_colors][spatial-cache][boundary-hint]")
{
    const bool transformed = GENERATE(false, true);
    CAPTURE(transformed);
    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 1);
    TriangleMesh source(its_make_cube(4., 4., 2.));
    source.translate(-2., -2., -1.);
    ModelVolume *part = object->add_volume(std::move(source), ModelVolumeType::MODEL_PART, false, false);
    if (transformed) {
        Transform3d transform = Transform3d::Identity();
        transform.translate(Vec3d(7., -3., 4.));
        transform.rotate(Eigen::AngleAxisd(.23, Vec3d(1., 2., 3.).normalized()));
        transform.scale(Vec3d(-1.7, .6, 1.2));
        part->set_transformation(transform);
    }
    // Like the real modifier, each circular cap consists of 360 thin fan
    // triangles. Its planes coincide with the source's top and bottom faces.
    TriangleMesh cylinder(its_make_cylinder(1., 2., PI / 180.));
    cylinder.translate(0., 0., -1.);
    ModelVolume *modifier = object->add_volume(std::move(cylinder), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    modifier->set_transformation(part->get_matrix());
    modifier->config.set("extruder", 2);
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#FF0000", "#0000FF"};
    const SolverColorRGB red {{1.f, 0.f, 0.f}}, blue {{0.f, 0.f, 1.f}};
    TextureMappingRegionBaseSnapshot hinted(*object, *part, mixed, colors);
    TextureMappingRegionBaseSnapshot exact(*object, *part, mixed, colors, 1, nullptr, false);
    REQUIRE(hinted.valid()); REQUIRE(exact.valid());
    const Transform3d to_part = part->get_matrix().inverse() * modifier->get_matrix();
    // The fixed modifier bounds are [-1,1]^3, with a 1e-8-relative boundary
    // tolerance. Probe both sides rather than widening that tolerance for speed.
    const double epsilon = std::sqrt(12.) * 1e-8;
    for (double side : {-1., 1.})
        for (double fraction : {0., .5, .99, 1.01, 2.}) {
            const Vec3d point = to_part * Vec3d(.5, .05, side * (1. + fraction * epsilon));
            const auto reference = exact.sample_at_print_z(point, 0.);
            REQUIRE(reference.outcome == TextureMappingSampleOutcome::Hit);
            CHECK(reference.rgb == (fraction <= 1. ? blue : red));
            // First establish a boundary hint, then vary the distance from it.
            CHECK(hinted.sample_at_print_z(to_part * Vec3d(.5, .05, side), 0.).rgb == blue);
            require_spatial_target_same(hinted.sample_at_print_z(point, 0.), reference);
        }
    std::vector<Vec3d> points;
    for (int row = 0; row < 9; ++row)
        for (int column = 0; column < 81; ++column) {
            const double x = -.95 + 1.9 * double(column) / 80.;
            const double y = -.8 + .2 * row;
            points.push_back(to_part * Vec3d(x, y, 1.));
            points.push_back(to_part * Vec3d(-x, y, -1.));
        }
    // Switching among noncoplanar faces must invalidate only the hint, never
    // skip the original BVH/ray fallback or extend an infinite triangle plane.
    const auto &mesh = modifier->mesh().its;
    for (size_t index = 0; index < mesh.indices.size(); index += 13) {
        const auto &triangle = mesh.indices[index];
        const Vec3d a = mesh.vertices[size_t(triangle[0])].cast<double>();
        const Vec3d b = mesh.vertices[size_t(triangle[1])].cast<double>();
        const Vec3d c = mesh.vertices[size_t(triangle[2])].cast<double>();
        const Vec3d center = (a + b + c) / 3.;
        Vec3d normal = (b - a).cross(c - a).normalized();
        if (normal.dot(center) < 0.) normal = -normal;
        for (double offset : {0., -.75 * epsilon, .75 * epsilon, 1.25 * epsilon})
            points.push_back(to_part * (center + offset * normal));
    }
    const Vec3d cap_outside = to_part * Vec3d(.9, .9, 1.);
    CHECK(exact.sample_at_print_z(cap_outside, 0.).rgb == red);
    CHECK(hinted.sample_at_print_z(cap_outside, 0.).rgb == red);
    points.push_back(cap_outside);
    for (const Vec3d &point : points)
        require_spatial_target_same(hinted.sample_at_print_z(point, 0.), exact.sample_at_print_z(point, 0.));
    // Query the same two cap families concurrently. An atomic hint can be
    // replaced by another worker at any time, but can only prove a true hit.
    TextureMappingRegionBaseSnapshot shared(*object, *part, mixed, colors);
    std::vector<SolverColorRGB> expected;
    for (const Vec3d &point : points) expected.push_back(exact.sample_at_print_z(point, 0.).rgb);
    std::atomic<bool> identical {true};
    std::vector<std::thread> workers;
    for (size_t worker = 0; worker < 4; ++worker)
        workers.emplace_back([&, worker, shared]() {
            for (size_t index = worker; index < points.size(); index += 4) {
                const auto actual = shared.sample_at_print_z(points[index], 0.);
                if (actual.outcome != TextureMappingSampleOutcome::Hit || actual.rgb != expected[index])
                    identical.store(false, std::memory_order_relaxed);
            }
        });
    for (auto &worker : workers) worker.join();
    CHECK(identical.load());
}

TEST_CASE("Concurrent typed spatial sampling preserves partial alpha and MMU leaf precedence",
          "[texture_mapping][target_color][region_colors][spatial-cache][boundary-hint][query-cursor]")
{
    const bool use_cursor = GENERATE(false, true);
    CAPTURE(use_cursor);
    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 1);
    TriangleMesh source(its_make_cube(4., 4., 2.));
    source.translate(-2., -2., -1.);
    ModelVolume *part = object->add_volume(std::move(source), ModelVolumeType::MODEL_PART, false, false);
    part->mmu_segmentation_facets.set_triangle_from_string(0, "08483");
    TriangleMesh cylinder(its_make_cylinder(1., 2., PI / 180.));
    cylinder.translate(0., 0., -1.);
    ModelVolume *modifier = object->add_volume(std::move(cylinder), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    modifier->config.set("extruder", 2);
    object->layer_config_ranges[{0., 2.}].set("extruder", 3);
    ImageTextureData image;
    image.image.width = image.image.height = 1;
    image.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    image.image.pixels_rgba = {51, 102, 204, 128};
    SurfaceTriangleUv uv;
    uv.valid = 1;
    uv.uv = {Vec2f(.5f, .5f), Vec2f(.5f, .5f), Vec2f(.5f, .5f)};
    image.triangle_uvs.resize(part->mesh().its.indices.size(), uv);
    REQUIRE(part->surface_color_data.replace_image_texture(image, part->mesh().its));
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#FF0000", "#0000FF", "#00FF00"};
    TextureMappingRegionBaseSnapshot oracle(*object, *part, mixed, colors, 1, nullptr, false);
    TextureMappingRegionBaseSnapshot shared(*object, *part, mixed, colors);
    TextureMappingTargetColorResolver resolver(*object, *part, mixed, colors);
    REQUIRE(oracle.valid()); REQUIRE(shared.valid()); REQUIRE(resolver.valid());
    struct Query { size_t triangle; Vec3d weights; SolverColorRGB expected; };
    std::vector<Query> queries;
    for (size_t triangle = 0; triangle < part->mesh().its.indices.size(); ++triangle) {
        const auto &indices = part->mesh().its.indices[triangle];
        for (int i = 0; i <= 8; ++i)
            for (int j = 0; j <= 8 - i; ++j) {
                const Vec3d weights(double(i) / 8., double(j) / 8., double(8 - i - j) / 8.);
                const Vec3d point = weights.x() * part->mesh().its.vertices[size_t(indices[0])].cast<double>() +
                    weights.y() * part->mesh().its.vertices[size_t(indices[1])].cast<double>() +
                    weights.z() * part->mesh().its.vertices[size_t(indices[2])].cast<double>();
                const auto base = oracle.sample_at_print_z(point, 1.);
                REQUIRE(base.outcome == TextureMappingSampleOutcome::Hit);
                const auto reference = resolver.sample_barycentric(triangle, weights, base.rgb);
                REQUIRE(reference.outcome == TextureMappingSampleOutcome::Hit);
                queries.push_back({triangle, weights, reference.rgb});
            }
    }
    std::atomic<bool> identical {true};
    std::vector<std::thread> workers;
    for (size_t worker = 0; worker < 4; ++worker)
        workers.emplace_back([&, worker, shared, resolver, cursor = TextureMappingRegionBaseQueryCursor()]() mutable {
            for (size_t repeat = 0; repeat < 4; ++repeat)
                for (size_t index = worker; index < queries.size(); index += 4) {
                    const Query &query = queries[index];
                    const auto actual = use_cursor ?
                        resolver.sample_barycentric(query.triangle, query.weights, shared, 1., cursor) :
                        resolver.sample_barycentric(query.triangle, query.weights, shared, 1.);
                    if (actual.outcome != TextureMappingSampleOutcome::Hit || actual.raw_channels != 0 ||
                        actual.component_channels != 0 || actual.rgb != query.expected)
                        identical.store(false, std::memory_order_relaxed);
                }
        });
    for (auto &worker : workers) worker.join();
    CHECK(identical.load());
    CHECK(*part->surface_color_data.image_texture() == image);
    const Query &first = queries.front();
    const auto &triangle = part->mesh().its.indices[first.triangle];
    const Vec3d point = first.weights.x() * part->mesh().its.vertices[size_t(triangle[0])].cast<double>() +
        first.weights.y() * part->mesh().its.vertices[size_t(triangle[1])].cast<double>() +
        first.weights.z() * part->mesh().its.vertices[size_t(triangle[2])].cast<double>();
    const auto default_base = oracle.sample(point);
    REQUIRE(default_base.outcome == TextureMappingSampleOutcome::Hit);
    const auto default_expected = resolver.sample_barycentric(first.triangle, first.weights, default_base.rgb);
    model.clear_objects();
    CHECK(resolver.sample_barycentric(first.triangle, first.weights, shared, 1.).rgb == first.expected);
    TextureMappingRegionBaseQueryCursor after_destruction;
    CHECK(resolver.sample_barycentric(first.triangle, first.weights, shared, 1., after_destruction).rgb == first.expected);
    require_spatial_target_same(resolver.sample_barycentric(first.triangle, first.weights, shared, after_destruction), default_expected);
}


TEST_CASE("Worker cursors reuse cell proofs without caching unknown point membership or height colors",
          "[texture_mapping][target_color][region_colors][spatial-cache][query-cursor]")
{
    const bool mirrored = GENERATE(false, true);
    CAPTURE(mirrored);
    Model model;
    ModelObject *object = model.add_object();
    object->config.set("extruder", 1);
    TriangleMesh source(its_make_cube(8., 8., 8.));
    source.translate(-4., -4., -4.);
    ModelVolume *part = object->add_volume(std::move(source), ModelVolumeType::MODEL_PART, false, false);
    if (mirrored) {
        Transform3d transform = Transform3d::Identity();
        transform.translate(Vec3d(7., -3., 4.));
        transform.rotate(Eigen::AngleAxisd(.23, Vec3d(1., 2., 3.).normalized()));
        transform.scale(Vec3d(-1.7, .6, 1.2));
        part->set_transformation(transform);
    }
    ModelVolume *outer = object->add_volume(centered_region_modifier(), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    Transform3d outer_local = Transform3d::Identity();
    outer_local.translate(Vec3d(.04, .04, .04));
    outer_local.scale(Vec3d(.01, .01, .01));
    outer->set_transformation(part->get_matrix() * outer_local);
    outer->config.set("extruder", 2);
    ModelVolume *inner = object->add_volume(centered_region_modifier(), ModelVolumeType::PARAMETER_MODIFIER, false, false);
    Transform3d inner_local = Transform3d::Identity();
    inner_local.translate(Vec3d(.043, .042, .04));
    inner_local.scale(Vec3d(.002, .002, .002));
    inner->set_transformation(part->get_matrix() * inner_local);
    inner->config.set("extruder", 4);
    object->layer_config_ranges[{0., .25}].set("extruder", 3);
    MixedFilamentManager mixed;
    const std::vector<std::string> colors {"#FF0000", "#0000FF", "#00FF00", "#FF00FF"};
    const SolverColorRGB red {{1.f, 0.f, 0.f}}, blue {{0.f, 0.f, 1.f}},
                         green {{0.f, 1.f, 0.f}}, magenta {{1.f, 0.f, 1.f}};
    TextureMappingRegionBaseSnapshot snapshot(*object, *part, mixed, colors);
    TextureMappingRegionBaseSnapshot exact(*object, *part, mixed, colors, 1, nullptr, false);
    REQUIRE(snapshot.valid()); REQUIRE(exact.valid());
    TextureMappingRegionBaseQueryCursor cursor;
    const Vec3d nested(.043, .042, .04), outer_only(.035, .04, .04), outside(.08, .04, .04);
    // These points are all in one .125mm cell. That cell crosses both real
    // modifier boundaries and must remain unknown even after an interior hit.
    for (int repeat = 0; repeat < 6; ++repeat) {
        CHECK(snapshot.sample_at_print_z(nested, .1, cursor).rgb == magenta);
        CHECK(snapshot.sample_at_print_z(outside, .1, cursor).rgb == green);
        CHECK(snapshot.sample_at_print_z(outer_only, .1, cursor).rgb == blue);
        CHECK(snapshot.sample_at_print_z(outside, .3, cursor).rgb == red);
        for (const Vec3d &point : {nested, outside, outer_only}) {
            require_spatial_target_same(snapshot.sample(point, cursor), exact.sample(point));
            require_spatial_target_same(snapshot.sample_at_print_z(point, .1, cursor), exact.sample_at_print_z(point, .1));
            // Reusing this very cursor with the disabled oracle must not turn
            // either its local cell proof or its face hints back on.
            require_spatial_target_same(exact.sample_at_print_z(point, .3, cursor), exact.sample_at_print_z(point, .3));
        }
    }
    // A copied cursor keeps its own value state. Bind the copy to a new
    // snapshot whose stable membership changed in the same source cell.
    const Vec3d far(2., 2., 2.);
    CHECK(snapshot.sample_at_print_z(far, .3, cursor).rgb == red);
    auto independent = cursor;
    Transform3d moved = Transform3d::Identity();
    moved.translate(far);
    moved.scale(Vec3d(.3, .3, .3));
    outer->set_transformation(part->get_matrix() * moved);
    TextureMappingRegionBaseSnapshot changed(*object, *part, mixed, colors);
    REQUIRE(changed.valid());
    CHECK(changed.sample_at_print_z(far, .3, independent).rgb == blue);
    CHECK(snapshot.sample_at_print_z(far, .3, cursor).rgb == red);
    CHECK(snapshot.sample_at_print_z(nested, .1, independent).rgb == magenta);
    independent.reset();
    CHECK(snapshot.sample_at_print_z(nested, .1, cursor).rgb == magenta);
    CHECK(changed.sample_at_print_z(far, .3, independent).rgb == blue);
    CHECK(snapshot.sample_at_print_z(Vec3d(std::numeric_limits<double>::infinity(), 0., 0.), .3, cursor).error ==
        TextureMappingSampleError::InvalidQuery);
    CHECK(snapshot.sample_at_print_z(far, std::numeric_limits<double>::quiet_NaN(), cursor).error ==
        TextureMappingSampleError::InvalidQuery);
    object->config.set("extruder", 99);
    TextureMappingRegionBaseSnapshot invalid(*object, *part, mixed, colors);
    CHECK_FALSE(invalid.valid());
    CHECK(invalid.sample_at_print_z(far, .3, cursor).error == TextureMappingSampleError::InvalidSource);
    CHECK(changed.sample_at_print_z(far, .3, cursor).rgb == blue);
}

TEST_CASE("A worker cursor owns its snapshot identity only until its final value copy is reset",
          "[texture_mapping][target_color][region_colors][query-cursor]")
{
    TextureMappingRegionBaseQueryCursor cursor;
    TextureMappingRegionBaseQueryCursor copy;
    std::weak_ptr<const TriangleMesh> modifier_mesh;
    {
        Model model;
        ModelObject *object = model.add_object();
        object->config.set("extruder", 1);
        ModelVolume *part = object->add_volume(region_target_vertical_triangle(), ModelVolumeType::MODEL_PART, false, false);
        ModelVolume *modifier = object->add_volume(centered_region_modifier(), ModelVolumeType::PARAMETER_MODIFIER, false, false);
        modifier->set_offset(Vec3d(0., 0., 5.));
        modifier->config.set("extruder", 2);
        MixedFilamentManager mixed;
        const std::vector<std::string> colors {"#FF0000", "#0000FF"};
        TextureMappingRegionBaseSnapshot snapshot(*object, *part, mixed, colors);
        REQUIRE(snapshot.valid());
        REQUIRE(snapshot.sample_at_print_z(Vec3d(0., 0., 5.), 5., cursor).outcome == TextureMappingSampleOutcome::Hit);
        modifier_mesh = modifier->mesh_ptr();
        copy = cursor;
    }
    // No model or public Snapshot remains. The cursor's immutable owner keeps
    // the original identity alive, preventing address reuse/ABA stale hits.
    CHECK_FALSE(modifier_mesh.expired());
    cursor.reset();
    CHECK_FALSE(modifier_mesh.expired());
    copy.reset();
    CHECK(modifier_mesh.expired());
}
