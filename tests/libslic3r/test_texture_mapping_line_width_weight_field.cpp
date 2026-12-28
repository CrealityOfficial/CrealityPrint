#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TextureMappingSurfaceSampler.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/VirtualFilamentResolver.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

using namespace Slic3r;

namespace {
class NonlinearWeightPredictor final : public ColorMixPredictor {
public:
    SolverColorRGB predict(const std::vector<SolverColorRGB> &,
                           const std::vector<float> &weights, MixModel) const override
    {
        return {{weights[0] * weights[0], 0.f, weights[1]}};
    }
};

TriangleMesh concave_prism(size_t vertical_bands = 1)
{
    REQUIRE(vertical_bands > 0);
    indexed_triangle_set mesh;
    const std::array<Vec2f, 6> polygon {{ {0.f, 0.f}, {6.f, 0.f}, {6.f, 2.f},
                                       {2.f, 2.f}, {2.f, 6.f}, {0.f, 6.f} }};
    for (size_t level = 0; level <= vertical_bands; ++level)
        for (const Vec2f &point : polygon)
            mesh.vertices.emplace_back(point.x(), point.y(), 2.f * float(level) / float(vertical_bands));
    const std::array<Vec3i32, 4> cap {{ {0, 1, 3}, {1, 2, 3}, {0, 3, 5}, {3, 4, 5} }};
    const int top = int(vertical_bands * 6);
    for (const Vec3i32 &triangle : cap) {
        mesh.indices.emplace_back(triangle[2], triangle[1], triangle[0]);
        mesh.indices.emplace_back(triangle[0] + top, triangle[1] + top, triangle[2] + top);
    }
    for (size_t band = 0; band < vertical_bands; ++band)
        for (int a = 0; a < 6; ++a) {
            const int lower = int(band * 6);
            const int b = (a + 1) % 6;
            mesh.indices.emplace_back(lower + a, lower + b, lower + b + 6);
            mesh.indices.emplace_back(lower + a, lower + b + 6, lower + a + 6);
        }
    return TriangleMesh(std::move(mesh));
}

ImageTextureData constant_image(const ModelVolume &volume, const std::array<uint8_t, 4> &color)
{
    ImageTextureData image;
    image.image.width = image.image.height = 1;
    image.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    image.image.pixels_rgba.assign(color.begin(), color.end());
    image.triangle_uvs.resize(volume.mesh().its.indices.size());
    for (SurfaceTriangleUv &uv : image.triangle_uvs) {
        uv.valid = 1;
        uv.uv = {Vec2f(0.5f, 0.5f), Vec2f(0.5f, 0.5f), Vec2f(0.5f, 0.5f)};
    }
    return image;
}

struct FieldFixture {
    Model model;
    Print print;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    ModelObject *object = nullptr;
    unsigned zone_id = 0;
    PrintObject *printed = nullptr;
    Layer *layer = nullptr;

    explicit FieldFixture(bool bound = true, size_t physical_count = 2, size_t vertical_bands = 1)
    {
        REQUIRE((physical_count == 1 || physical_count == 2));
        config.set_key_value("filament_colour", new ConfigOptionStrings(physical_count == 1 ?
            std::vector<std::string>{"#FF0000"} : std::vector<std::string>{"#FF0000", "#0000FF"}));
        config.set_key_value("filament_diameter", new ConfigOptionFloats(std::vector<double>(physical_count, 1.75)));
        config.set("single_extruder_multi_material", true);
        config.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
        config.set_key_value("filament_map", new ConfigOptionInts(std::vector<int>(physical_count, 1)));
        config.set_key_value("filament_map_2", new ConfigOptionInts(std::vector<int>(physical_count, 0)));
        config.set_key_value("nozzle_diameter", new ConfigOptionFloats({0.4}));
        config.set_key_value("min_layer_height", new ConfigOptionFloats({0.07}));
        config.set_key_value("max_layer_height", new ConfigOptionFloats({0.3}));
        config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats(std::vector<double>(physical_count * physical_count, 0.)));
        config.set_key_value("flush_volumes_vector", new ConfigOptionFloats(std::vector<double>(physical_count * physical_count, 0.)));
        config.set("wall_filament", 1);
        config.set("sparse_infill_filament", 1);
        config.set("solid_infill_filament", 1);
        config.set("machine_is_belt", false);
        config.set_key_value("enable_mixed_color_sublayer", new ConfigOptionBool(true));
        MixedFilamentManager mixed;
        TextureMappingZone zone;
        zone.stable_id = 17;
        zone.component_ids = physical_count == 1 ? std::vector<unsigned>{1} : std::vector<unsigned>{1, 2};
        TextureMappingManager texture;
        REQUIRE(texture.try_replace_zones({zone}, texture_mapping_id_context(physical_count, mixed)));
        zone_id = *texture.runtime_id_for_stable_id(zone.stable_id);
        config.set("texture_mapping_definitions", texture.serialize_definitions());
        object = model.add_object();
        object->name = "concave-weight-field";
        object->add_volume(concave_prism(vertical_bands))->name = "first-source";
        object->add_instance();
        object->config.set("extruder", 1);
        if (bound) {
            object->config.set("wall_filament", int(zone_id));
            ModelVolume &volume = *object->volumes.front();
            REQUIRE(volume.surface_color_data.replace_image_texture(
                constant_image(volume, {{0, 0, 0, 0}}), volume.mesh().its));
        }
        object->volumes.front()->config.set("wall_filament", int(zone_id));
        print.set_status_silent();
        print.set_no_check_flag(false);
    }

    void apply()
    {
        print.apply(model, config);
        REQUIRE(print.objects().size() == 1);
        printed = const_cast<PrintObject *>(print.objects().front());
        layer = printed->add_layer(1, 0.2, 0.3, 0.2);
        for (const auto &region : printed->all_regions())
            layer->add_region(&region.get());
        REQUIRE_FALSE(layer->regions().empty());
    }

    LayerRegion &region_for(const std::string &volume_name)
    {
        for (LayerRegion *region : layer->regions()) {
            const auto selected = select_texture_mapping_surface_sources(
                printed->shared_regions(), &region->region(), layer->slice_z);
            if (selected.ready() && selected.model_part_volumes.size() == 1 &&
                selected.model_part_volumes.front()->name == volume_name)
                return *region;
        }
        FAIL("Expected a distinct source region");
        return *layer->regions().front();
    }

    TextureMappingSurfaceSample query(double x, double y) const
    {
        const Vec3d transformed = printed->trafo_centered() * Vec3d(x, y, 0.2);
        TextureMappingSurfaceSample sample;
        sample.local_position_mm = transformed.head<2>();
        sample.local_point_scaled = Point::new_scale(sample.local_position_mm);
        sample.world_position_mm = transformed;
        sample.layer_index = layer->id();
        return sample;
    }
};

TextureMappingOffsetContext context_for_field()
{
    TextureMappingOffsetContext context;
    context.mode = TextureMappingSidewallExecutionMode::LineWidth;
    context.layer_index = 1;
    context.component_colors = {{{1.f, 0.f, 0.f}}, {{0.f, 0.f, 1.f}}};
    context.solver_options.dithering_enabled = false;
    return context;
}

void require_same_weights(const TextureMappingRgbSampleResult &actual,
                          const TextureMappingRgbSampleResult &expected)
{
    REQUIRE(actual.outcome == TextureMappingSampleOutcome::Hit);
    REQUIRE(actual.component_channels == expected.component_channels);
    CHECK(actual.raw_channels == 0);
    for (size_t i = 0; i < actual.component_channels; ++i)
        CHECK(actual.component_weights[i] == Approx(expected.component_weights[i]).margin(1e-6));
}
}

TEST_CASE("Line width XY field accepts a concave centerline beyond the finite surface tolerance",
          "[texture-mapping][line-width-weight-field]")
{
    FieldFixture fixture;
    fixture.apply();
    const auto context = context_for_field();
    TextureMappingSurfaceSamplerOptions options;
    options.line_width_mm = 0.95;
    options.sampling_resolution_mm = 0.08;
    const auto query = fixture.query(2.0 - 0.475, 2.0 - 0.475);
    // At the inward miter of this L-shaped prism both finite boundary rays
    // end at (2,2); the centerline is sqrt(2)*half_width from that endpoint.
    REQUIRE(std::hypot(0.475, 0.475) > options.line_width_mm * 0.5);
    TextureMappingSurfaceSampler strict(*fixture.printed, fixture.region_for("first-source"), options);
    REQUIRE(strict.ready());
    const auto old_result = strict.sample(query);
    REQUIRE(old_result.outcome == TextureMappingSampleOutcome::Error);
    CHECK(old_result.error == TextureMappingSampleError::MissingRequiredSurface);
    TextureMappingLineWidthWeightField field(*fixture.printed, fixture.region_for("first-source"), context, options);
    REQUIRE(field.ready());
    REQUIRE(field.sample_count() > field.segment_count());
    const auto result = field.sample(query);
    REQUIRE(result.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(result.component_channels == 2);
    CHECK(result.raw_channels == 0);
}

TEST_CASE("Line width XY field resolves image coverage and model background before interpolation",
          "[texture-mapping][line-width-weight-field]")
{
    FieldFixture fixture;
    SolverColorRGB target {{1.f, 0.f, 0.f}};
    SECTION("Physical background under a transparent projection") {}
    SECTION("Image takes priority over the physical background") {
        REQUIRE(fixture.object->volumes.front()->surface_color_data.replace_image_texture(
            constant_image(*fixture.object->volumes.front(), {{0, 0, 255, 255}}),
            fixture.object->volumes.front()->mesh().its));
        target = {{0.f, 0.f, 1.f}};
    }
    SECTION("Transparent image reveals the physical background") {
        REQUIRE(fixture.object->volumes.front()->surface_color_data.replace_image_texture(
            constant_image(*fixture.object->volumes.front(), {{0, 0, 255, 0}}),
            fixture.object->volumes.front()->mesh().its));
    }
    fixture.apply();
    const auto context = context_for_field();
    TextureMappingMaterialWeightResolver resolver(context);
    REQUIRE(resolver.valid());
    TextureMappingLineWidthWeightField field(*fixture.printed, fixture.region_for("first-source"), context);
    REQUIRE(field.ready());
    require_same_weights(field.sample(fixture.query(1.5, 1.5)),
                         resolver.resolve(TextureMappingRgbSampleResult::hit(target)));
}

TEST_CASE("Line width XY field retains nearest raw mask Miss without borrowing neighboring coverage",
          "[texture-mapping][line-width-weight-field]")
{
    FieldFixture fixture(false);
    ModelVolume &volume = *fixture.object->volumes.front();
    RawAtlasInput raw;
    raw.width = 2; raw.height = 1; raw.channels = 2;
    raw.bytes = {255, 0, 0, 255};
    raw.mask = {0, 255};
    raw.channel_semantics = {"R", "B"};
    raw.triangle_uvs.resize(volume.mesh().its.indices.size());
    for (SurfaceTriangleUv &uv : raw.triangle_uvs) {
        uv.valid = 1;
        uv.uv = {Vec2f(0.75f, 0.5f), Vec2f(0.75f, 0.5f), Vec2f(0.75f, 0.5f)};
    }
    // Mask the two rays ending at the reentrant corner; other walls have Hit
    // samples. Coverage must follow the nearest sample, not a global average.
    for (size_t triangle = 12; triangle <= 15; ++triangle)
        raw.triangle_uvs[triangle].uv = {Vec2f(0.25f, 0.5f), Vec2f(0.25f, 0.5f), Vec2f(0.25f, 0.5f)};
    REQUIRE(volume.surface_color_data.replace_raw_atlas(raw, volume.mesh().its));
    fixture.apply();
    TextureMappingLineWidthWeightField field(*fixture.printed, fixture.region_for("first-source"), context_for_field());
    REQUIRE(field.ready());
    CHECK(field.sample(fixture.query(1.5, 1.5)).outcome == TextureMappingSampleOutcome::Miss);
    const auto covered = field.sample(fixture.query(0., 1.));
    REQUIRE(covered.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(covered.raw_channels == 2);
    CHECK(covered.component_channels == 0);
}

TEST_CASE("Line width XY field restricts extrapolation to its owned print region",
          "[texture-mapping][line-width-weight-field]")
{
    FieldFixture fixture;
    ModelVolume &first = *fixture.object->volumes.front();
    first.config.set("wall_loops", 2);
    ModelVolume *second = fixture.object->add_volume(make_cube(6, 6, 2));
    second->name = "second-source";
    second->set_offset(Vec3d(20., 0., 0.));
    second->config.set("wall_filament", int(fixture.zone_id));
    second->config.set("wall_loops", 3);
    REQUIRE(second->surface_color_data.replace_image_texture(
        constant_image(*second, {{0, 0, 255, 255}}), second->mesh().its));
    fixture.apply();
    const auto context = context_for_field();
    TextureMappingLineWidthWeightField first_field(*fixture.printed, fixture.region_for("first-source"), context);
    TextureMappingLineWidthWeightField second_field(*fixture.printed, fixture.region_for("second-source"), context);
    REQUIRE(first_field.ready());
    REQUIRE(second_field.ready());
    CHECK(first_field.source_count() == 1);
    CHECK(second_field.source_count() == 1);
    const auto query = fixture.query(20., 3.);
    TextureMappingMaterialWeightResolver resolver(context);
    require_same_weights(first_field.sample(query), resolver.resolve(TextureMappingRgbSampleResult::hit({{1.f, 0.f, 0.f}})));
    require_same_weights(second_field.sample(query), resolver.resolve(TextureMappingRgbSampleResult::hit({{0.f, 0.f, 1.f}})));
}

TEST_CASE("Line width XY field interpolates solved components instead of solving averaged RGB",
          "[texture-mapping][line-width-weight-field]")
{
    FieldFixture fixture;
    ModelVolume &volume = *fixture.object->volumes.front();
    auto image = constant_image(volume, {{255, 0, 0, 255}});
    image.image.width = 2;
    image.image.pixels_rgba = {255, 0, 0, 255, 0, 0, 255, 255};
    for (SurfaceTriangleUv &uv : image.triangle_uvs)
        uv.uv = {Vec2f(0.f, 0.5f), Vec2f(0.f, 0.5f), Vec2f(0.f, 0.5f)};
    for (size_t triangle : {size_t(8), size_t(9)})
        image.triangle_uvs[triangle].uv = {Vec2f(1.f, 0.5f), Vec2f(1.f, 0.5f), Vec2f(1.f, 0.5f)};
    REQUIRE(volume.surface_color_data.replace_image_texture(std::move(image), volume.mesh().its));
    fixture.apply();
    auto context = context_for_field();
    NonlinearWeightPredictor predictor;
    context.mix_predictor = &predictor;
    context.solver_options.color_metric = ColorMetric::RGB;
    TextureMappingLineWidthWeightField field(*fixture.printed, fixture.region_for("first-source"), context);
    REQUIRE(field.ready());
    const auto result = field.sample(fixture.query(0., 0.));
    REQUIRE(result.outcome == TextureMappingSampleOutcome::Hit);
    REQUIRE(result.component_channels == 2);
    // Symmetric red/blue walls have weights (1,0)/(0,1). Their spatial average
    // stays around (0.5,0.5); compact normalization belongs to path execution.
    CHECK(result.component_weights[0] > 0.3f);
    CHECK(result.component_weights[0] < 0.7f);
    CHECK(result.component_weights[1] > 0.3f);
    CHECK(result.component_weights[1] < 0.7f);
    TextureMappingMaterialWeightResolver resolver(context);
    const auto solved_average = resolver.resolve(TextureMappingRgbSampleResult::hit({{0.5f, 0.f, 0.5f}}));
    REQUIRE(solved_average.outcome == TextureMappingSampleOutcome::Hit);
    // For this nonlinear predictor, solving RGB (0.5,0,0.5) minimizes
    // (w*w-0.5)^2+(0.5-w)^2, whose optimum is cbrt(0.25), around 0.63.
    CHECK(solved_average.component_weights[0] == Approx(0.625f).margin(0.03));
    CHECK(std::abs(solved_average.component_weights[0] - result.component_weights[0]) > 0.05f);
    for (size_t component = 0; component < 2; ++component) {
        context.active_component_index = component;
        const auto inset = texture_mapping_surface_inset_mm(context, fixture.query(0., 0.), result);
        REQUIRE(inset);
        CHECK(*inset < 0.05f);
    }
}

TEST_CASE("Line width XY field retains a nearest source error",
          "[texture-mapping][line-width-weight-field]")
{
    FieldFixture fixture(false);
    ModelVolume &volume = *fixture.object->volumes.front();
    REQUIRE(volume.surface_color_data.replace_image_texture(
        constant_image(volume, {{255, 0, 0, 128}}), volume.mesh().its));
    fixture.apply();
    TextureMappingLineWidthWeightField field(*fixture.printed, fixture.region_for("first-source"), context_for_field());
    REQUIRE(field.ready());
    const auto result = field.sample(fixture.query(1.5, 1.5));
    CHECK(result.outcome == TextureMappingSampleOutcome::Error);
    CHECK(result.error == TextureMappingSampleError::MissingBackground);
}

TEST_CASE("Prepared line width weights apply gamma and material calibration exactly once",
          "[texture-mapping][line-width-weight-field]")
{
    auto context = context_for_field();
    context.sidewall_options.tone_gamma = 1.7f;
    context.sidewall_options.filament_overhang_contrast_pct = 170.f;
    context.sidewall_options.component_strength_pct = {65.f, 85.f};
    context.sidewall_options.component_minimum_offset_pct = {15.f, 25.f};
    context.sidewall_options.td_calibration_mode = TextureMappingTDCalibrationMode::Absolute;
    context.sidewall_options.component_transmission_distances_mm = {0.8f, 1.3f};
    context.global_strength = 0.7;
    context.previous_component_index = 1;
    const auto rgb = TextureMappingRgbSampleResult::hit({{140.f / 255.f, 25.f / 255.f, 180.f / 255.f}});
    TextureMappingMaterialWeightResolver resolver(context);
    REQUIRE(resolver.valid());
    const auto prepared = resolver.resolve(rgb);
    REQUIRE(prepared.outcome == TextureMappingSampleOutcome::Hit);
    REQUIRE(prepared.component_channels == 2);
    require_same_weights(resolver.resolve(prepared), prepared);
    TextureMappingSurfaceSample query;
    query.layer_index = context.layer_index;
    const auto direct = texture_mapping_surface_inset_mm(context, query, rgb);
    const auto from_weights = texture_mapping_surface_inset_mm(context, query, prepared);
    REQUIRE(direct);
    REQUIRE(from_weights);
    CHECK(*from_weights == Approx(*direct).margin(1e-6));
    FieldFixture fixture;
    REQUIRE(fixture.object->volumes.front()->surface_color_data.replace_image_texture(
        constant_image(*fixture.object->volumes.front(), {{140, 25, 180, 255}}),
        fixture.object->volumes.front()->mesh().its));
    fixture.apply();
    context.layer_index = fixture.layer->id();
    TextureMappingLineWidthWeightField field(*fixture.printed, fixture.region_for("first-source"), context);
    REQUIRE(field.ready());
    const auto field_query = fixture.query(1.5, 1.5);
    const auto field_sample = field.sample(field_query);
    require_same_weights(field_sample, prepared);
    const auto field_inset = texture_mapping_surface_inset_mm(context, field_query, field_sample);
    const auto field_direct = texture_mapping_surface_inset_mm(context, field_query, rgb);
    REQUIRE(field_inset);
    REQUIRE(field_direct);
    CHECK(*field_inset == Approx(*field_direct).margin(1e-6));
    context.active_component_index = 1;
    context.previous_component_index = 0;
    const auto second_inset = texture_mapping_surface_inset_mm(context, field_query, field_sample);
    const auto second_direct = texture_mapping_surface_inset_mm(context, field_query, rgb);
    REQUIRE(second_inset);
    REQUIRE(second_direct);
    CHECK(*second_inset == Approx(*second_direct).margin(1e-6));
    const auto raw = TextureMappingRgbSampleResult::raw_hit({{0.2f, 0.8f, 0.f, 0.f}}, 2);
    const auto preserved = resolver.resolve(raw);
    CHECK(preserved.raw_channels == 2);
    CHECK(preserved.component_channels == 0);
    CHECK(preserved.raw_weights == raw.raw_weights);
    CHECK(resolver.resolve(TextureMappingRgbSampleResult::miss()).outcome == TextureMappingSampleOutcome::Miss);
    const auto error = resolver.resolve(TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidUv));
    CHECK(error.outcome == TextureMappingSampleOutcome::Error);
    CHECK(error.error == TextureMappingSampleError::InvalidUv);
}

TEST_CASE("Line width XY field defers ordered dithering to the path query and rejects exhausted budgets",
          "[texture-mapping][line-width-weight-field]")
{
    FieldFixture fixture;
    REQUIRE(fixture.object->volumes.front()->surface_color_data.replace_image_texture(
        constant_image(*fixture.object->volumes.front(), {{140, 0, 180, 255}}),
        fixture.object->volumes.front()->mesh().its));
    fixture.apply();
    auto context = context_for_field();
    context.solver_options.dithering_enabled = true;
    context.ordered_bayer = TextureMappingOrderedBayerOptions{};
    TextureMappingLineWidthWeightField field(*fixture.printed, fixture.region_for("first-source"), context);
    REQUIRE(field.ready());
    const auto query = fixture.query(1.5, 1.5);
    const auto sample = field.sample(query);
    REQUIRE(sample.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(sample.component_channels == 0);
    CHECK(sample.raw_channels == 0);
    CHECK(sample.rgb[0] == Approx(140.f / 255.f));
    CHECK(sample.rgb[2] == Approx(180.f / 255.f));
    const auto actual_inset = texture_mapping_surface_inset_mm(context, query, sample);
    const auto expected_inset = texture_mapping_surface_inset_mm(context, query,
        TextureMappingRgbSampleResult::hit({{140.f / 255.f, 0.f, 180.f / 255.f}}));
    REQUIRE(actual_inset);
    REQUIRE(expected_inset);
    CHECK(*actual_inset == Approx(*expected_inset));
    TextureMappingSurfaceSamplerOptions limited;
    limited.max_weight_field_samples = 1;
    TextureMappingLineWidthWeightField exhausted(*fixture.printed, fixture.region_for("first-source"), context, limited);
    CHECK_FALSE(exhausted.ready());
    CHECK(exhausted.status() == TextureMappingSurfaceSamplerStatus::ResourceLimitExceeded);
    CHECK(exhausted.sample(query).outcome == TextureMappingSampleOutcome::Error);
}

TEST_CASE("Line width XY field construction observes print cancellation",
          "[texture-mapping][line-width-weight-field]")
{
    FieldFixture fixture;
    fixture.apply();
    fixture.print.cancel();
    REQUIRE_THROWS_AS(TextureMappingLineWidthWeightField(
        *fixture.printed, fixture.region_for("first-source"), context_for_field()), CanceledException);
}

TEST_CASE("A sole color solver component has one exact physical candidate",
          "[texture-mapping][single-component][color-solver]")
{
    const SolverColorRGB physical {{0.12345f, 0.45678f, 0.78901f}};
    class CountingPredictor final : public ColorMixPredictor {
    public:
        mutable size_t calls = 0;
        SolverColorRGB predict(const std::vector<SolverColorRGB> &,
                               const std::vector<float> &, MixModel) const override
        {
            ++calls;
            return {{0.f, 0.f, 0.f}};
        }
    } predictor;
    CHECK(color_solver_candidate_count(0) == 0);
    CHECK(color_solver_candidate_count(1) == 1);
    CHECK(color_solver_candidate_count(1, 0) == 0);
    CHECK(color_solver_candidate_count(2) == 41);
    for (MixModel model : {MixModel::PigmentPainter, MixModel::PrusaFdmMixer}) {
        const auto candidates = build_color_solver_candidates({physical}, model, kColorSolverTotalUnits, predictor);
        REQUIRE_FALSE(candidates.empty());
        REQUIRE(candidates.candidates.size() == 1);
        CHECK(candidates.candidates.front().weights == std::vector<float>{1.f});
        CHECK(candidates.candidates.front().rgb == physical);
        CHECK(predictor.calls == 0);
        CHECK(generic_color_mix_predictor().predict({physical}, {1.f}, model) == physical);
        for (ColorMetric metric : {ColorMetric::RGB, ColorMetric::Oklab, ColorMetric::OklabSoftCap4Dark4}) {
            const auto result = solve_color_solver_closest_mix(candidates, {{1.f, 0.f, 0.f}}, metric);
            REQUIRE(result.valid);
            CHECK_FALSE(result.used_single_component_fallback);
            CHECK(result.weights == std::vector<float>{1.f});
            CHECK(result.predicted_rgb == physical);
            CHECK(std::isfinite(result.distance_squared));
        }
    }
}

TEST_CASE("A sole Texture Mapping material stays fully visible in both execution modes",
          "[texture-mapping][single-component][line-width-weight-field]")
{
    for (auto mode : {TextureMappingSidewallExecutionMode::LineWidth,
                      TextureMappingSidewallExecutionMode::PerimeterPathV2}) {
        for (bool dithered : {false, true}) {
            auto context = context_for_field();
            context.mode = mode;
            context.component_colors.resize(1);
            context.solver_options.dithering_enabled = dithered;
            // No Bayer coordinates are needed for a sole physical material.
            context.ordered_bayer.reset();
            context.sidewall_options.tone_gamma = 0.5f;
            context.sidewall_options.filament_overhang_contrast_pct = 300.f;
            context.sidewall_options.component_strength_pct = {0.f};
            context.sidewall_options.component_minimum_offset_pct = {75.f};
            context.sidewall_options.component_transmission_distances_mm = {50.f};
            context.sidewall_options.td_calibration_mode = TextureMappingTDCalibrationMode::Neighbor;
            context.previous_component_index = 0;
            TextureMappingSurfaceSample query;
            query.layer_index = context.layer_index;
            TextureMappingMaterialWeightResolver resolver(context);
            REQUIRE(resolver.valid());
            const auto calibration = texture_mapping_raw_visibility_calibration(context);
            REQUIRE(calibration);
            CHECK(calibration->apply(0.f) == Approx(1.f));
            CHECK(calibration->apply(0.37f) == Approx(1.f));
            for (const SolverColorRGB rgb : {SolverColorRGB{{0.f, 0.f, 0.f}},
                                             SolverColorRGB{{1.f, 1.f, 1.f}},
                                             SolverColorRGB{{0.f, 0.f, 1.f}}}) {
                const auto result = resolver.resolve(TextureMappingRgbSampleResult::hit(rgb));
                REQUIRE(result.outcome == TextureMappingSampleOutcome::Hit);
                CHECK(result.component_channels == 1);
                CHECK(result.raw_channels == 0);
                CHECK(result.component_weights[0] == Approx(1.f));
                const auto visibility = texture_mapping_active_component_visibility(context, query, rgb);
                const auto inset = texture_mapping_surface_inset_mm(context, query, result);
                const auto direct_inset = texture_mapping_surface_inset_mm(context, query, rgb);
                REQUIRE(visibility);
                REQUIRE(inset);
                REQUIRE(direct_inset);
                CHECK(*visibility == Approx(1.f));
                CHECK(*inset == Approx(0.f));
                CHECK(*direct_inset == Approx(0.f));
                CHECK(context.maximum_outer_width_mm - *inset == Approx(context.maximum_outer_width_mm));
            }
            for (const auto stale : {
                     TextureMappingRgbSampleResult::raw_hit({{0.f, 0.25f, 0.5f, 1.f}}, 4),
                     TextureMappingRgbSampleResult::component_hit({{0.f, 0.25f, 0.5f, 1.f}}, 4)}) {
                const auto result = resolver.resolve(stale);
                REQUIRE(result.outcome == TextureMappingSampleOutcome::Hit);
                CHECK(result.component_channels == 1);
                CHECK(result.component_weights[0] == Approx(1.f));
                const auto inset = texture_mapping_surface_inset_mm(context, query, stale);
                REQUIRE(inset);
                CHECK(*inset == Approx(0.f));
            }
        }
    }
}

TEST_CASE("Singleton weight resolution retains source failures and rejects invalid queries",
          "[texture-mapping][single-component][line-width-weight-field]")
{
    auto context = context_for_field();
    context.component_colors.resize(1);
    TextureMappingMaterialWeightResolver resolver(context);
    REQUIRE(resolver.valid());
    CHECK(resolver.resolve(TextureMappingRgbSampleResult::miss()).outcome == TextureMappingSampleOutcome::Miss);
    const auto failure = TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidUv);
    CHECK(resolver.resolve(failure).error == TextureMappingSampleError::InvalidUv);
    const auto invalid_rgb = TextureMappingRgbSampleResult::hit({{std::numeric_limits<float>::quiet_NaN(), 0.f, 0.f}});
    CHECK(resolver.resolve(invalid_rgb).error == TextureMappingSampleError::NonFiniteColor);
    TextureMappingSurfaceSample query;
    query.layer_index = context.layer_index;
    CHECK_FALSE(texture_mapping_surface_inset_mm(context, query, failure));
    CHECK_FALSE(texture_mapping_surface_inset_mm(context, query, invalid_rgb));
    ++query.layer_index;
    CHECK_FALSE(texture_mapping_surface_inset_mm(context, query,
        TextureMappingRgbSampleResult::raw_hit({{0.f, 0.f, 0.f, 0.f}}, 4)));
    query.layer_index = context.layer_index;
    query.local_position_mm.x() = std::numeric_limits<double>::infinity();
    CHECK_FALSE(texture_mapping_surface_inset_mm(context, query, SolverColorRGB{{0.f, 0.f, 0.f}}));
    context.active_component_index = 1;
    CHECK_FALSE(TextureMappingMaterialWeightResolver(context).valid());
    context.active_component_index = 0;
    context.component_colors.clear();
    CHECK_FALSE(TextureMappingMaterialWeightResolver(context).valid());
    context = context_for_field();
    query.local_position_mm.setZero();
    CHECK_FALSE(texture_mapping_surface_inset_mm(context, query,
        TextureMappingRgbSampleResult::raw_hit({{0.f, 0.f, 0.f, 0.f}}, 4)));
}

TEST_CASE("Singleton V2 preserves the complete source contour without color-dependent geometry",
          "[texture-mapping][single-component][line-width-weight-field]")
{
    auto context = context_for_field();
    context.mode = TextureMappingSidewallExecutionMode::PerimeterPathV2;
    context.component_colors.resize(1);
    context.solver_options.dithering_enabled = true;
    const ExPolygon source(Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(6., 0.),
        Point::new_scale(6., 2.), Point::new_scale(2., 2.), Point::new_scale(2., 6.), Point::new_scale(0., 6.)}));
    size_t calls = 0;
    const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&calls](const TextureMappingSurfaceSample &) {
            ++calls;
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::MissingRequiredSurface);
        });
    REQUIRE(result.expolygons.size() == 1);
    CHECK(result.expolygons.front() == source);
    CHECK(result.report.outcome == TextureMappingGeometryOutcome::Unchanged);
    CHECK_FALSE(result.report.used_fallback());
    CHECK(result.report.sampled_point_count == 0);
    CHECK(calls == 0);
}

TEST_CASE("Singleton line width field accepts a retained four-channel raw atlas",
          "[texture-mapping][single-component][line-width-weight-field]")
{
    FieldFixture fixture(false, 1);
    ModelVolume &volume = *fixture.object->volumes.front();
    RawAtlasInput raw;
    raw.width = 1; raw.height = 1; raw.channels = 4;
    raw.bytes = {0, 80, 160, 255};
    raw.mask = {255};
    raw.channel_semantics = {"C", "M", "Y", "W"};
    raw.triangle_uvs.resize(volume.mesh().its.indices.size());
    for (SurfaceTriangleUv &uv : raw.triangle_uvs) {
        uv.valid = 1;
        uv.uv = {Vec2f(0.5f, 0.5f), Vec2f(0.5f, 0.5f), Vec2f(0.5f, 0.5f)};
    }
    REQUIRE(volume.surface_color_data.replace_raw_atlas(raw, volume.mesh().its));
    fixture.apply();
    for (bool dithered : {false, true}) {
        auto context = context_for_field();
        context.component_colors.resize(1);
        context.solver_options.dithering_enabled = dithered;
        TextureMappingLineWidthWeightField field(*fixture.printed, fixture.region_for("first-source"), context);
        REQUIRE(field.ready());
        const auto query = fixture.query(1.5, 1.5);
        const auto result = field.sample(query);
        REQUIRE(result.outcome == TextureMappingSampleOutcome::Hit);
        CHECK(result.component_channels == 1);
        CHECK(result.raw_channels == 0);
        CHECK(result.component_weights[0] == Approx(1.f));
        const auto inset = texture_mapping_surface_inset_mm(context, query, result);
        REQUIRE(inset);
        CHECK(*inset == Approx(0.f));
    }
}


namespace {
void require_same_cached_sample(const TextureMappingRgbSampleResult &actual,
                                const TextureMappingRgbSampleResult &expected)
{
    REQUIRE(actual.outcome == expected.outcome);
    CHECK(actual.error == expected.error);
    REQUIRE(actual.raw_channels == expected.raw_channels);
    REQUIRE(actual.component_channels == expected.component_channels);
    for (size_t channel = 0; channel < actual.rgb.size(); ++channel)
        CHECK(actual.rgb[channel] == Approx(expected.rgb[channel]).margin(1e-7));
    for (size_t channel = 0; channel < actual.raw_weights.size(); ++channel) {
        CHECK(actual.raw_weights[channel] == Approx(expected.raw_weights[channel]).margin(1e-7));
        CHECK(actual.component_weights[channel] == Approx(expected.component_weights[channel]).margin(1e-7));
    }
}

Layer *cache_test_layer(PrintObject &object, size_t id, double slice_z)
{
    Layer *layer = object.add_layer(int(id), 0.2, slice_z + 0.1, slice_z);
    for (const auto &region : object.all_regions())
        layer->add_region(&region.get());
    REQUIRE_FALSE(layer->regions().empty());
    return layer;
}

LayerRegion &cache_test_region(PrintObject &object, Layer &layer, const std::string &name)
{
    for (LayerRegion *region : layer.regions()) {
        const auto selected = select_texture_mapping_surface_sources(
            object.shared_regions(), &region->region(), layer.slice_z);
        if (selected.ready() && selected.model_part_volumes.size() == 1 &&
            selected.model_part_volumes.front()->name == name)
            return *region;
    }
    FAIL("Expected one owned source for the cache comparison");
    return *layer.regions().front();
}

TextureMappingSurfaceSample cache_test_query(const PrintObject &object, const Layer &layer,
                                             const Vec2d &object_xy)
{
    TextureMappingSurfaceSample sample;
    sample.world_position_mm = object.trafo_centered() * Vec3d(object_xy.x(), object_xy.y(), layer.slice_z);
    sample.local_position_mm = sample.world_position_mm->head<2>();
    sample.local_point_scaled = Point::new_scale(sample.local_position_mm);
    sample.layer_index = layer.id();
    return sample;
}
}

TEST_CASE("Cross-layer source caching preserves image, painted, masked and failed sample results",
          "[texture-mapping][line-width-weight-field][cross-layer-cache]")
{
    const int source_kind = GENERATE(0, 1, 2);
    CAPTURE(source_kind);
    FieldFixture fixture(source_kind == 0, 2, 4);
    ModelVolume &volume = *fixture.object->volumes.front();
    if (source_kind == 0) {
        ImageTextureData image = constant_image(volume, {{255, 0, 0, 128}});
        image.image.width = image.image.height = 2;
        image.image.pixels_rgba = {255, 0, 0, 255, 0, 0, 0, 0,
                                   0, 0, 255, 96, 0, 255, 0, 255};
        const auto &mesh = volume.mesh().its;
        const auto box = volume.mesh().bounding_box();
        for (size_t triangle = 0; triangle < mesh.indices.size(); ++triangle)
            for (int corner = 0; corner < 3; ++corner) {
                const Vec3f &point = mesh.vertices[size_t(mesh.indices[triangle][corner])];
                image.triangle_uvs[triangle].uv[corner] = Vec2f(
                    (point.x() - box.min.x()) / box.size().x(),
                    (point.z() - box.min.z()) / box.size().z());
            }
        REQUIRE(volume.surface_color_data.replace_image_texture(std::move(image), mesh));
        // Distinct leaves on neighboring faces also exercise shared-edge ties.
        volume.mmu_segmentation_facets.set_triangle_from_string(8, "08483");
        volume.mmu_segmentation_facets.set_triangle_from_string(9, "4");
    } else if (source_kind == 1) {
        RawAtlasInput raw;
        raw.width = 2; raw.height = 1; raw.channels = 2;
        raw.bytes = {255, 0, 0, 255};
        raw.mask = {0, 255};
        raw.channel_semantics = {"R", "B"};
        raw.triangle_uvs.resize(volume.mesh().its.indices.size());
        for (size_t triangle = 0; triangle < raw.triangle_uvs.size(); ++triangle) {
            auto &uv = raw.triangle_uvs[triangle];
            uv.valid = 1;
            const bool reentrant_wall = triangle >= 8 &&
                (triangle - 8) % 12 >= 4 && (triangle - 8) % 12 <= 7;
            const float u = reentrant_wall ? 0.25f : 0.75f;
            uv.uv = {Vec2f(u, 0.5f), Vec2f(u, 0.5f), Vec2f(u, 0.5f)};
        }
        REQUIRE(volume.surface_color_data.replace_raw_atlas(std::move(raw), volume.mesh().its));
    } else {
        REQUIRE(volume.surface_color_data.replace_image_texture(
            constant_image(volume, {{255, 0, 0, 128}}), volume.mesh().its));
    }
    fixture.apply();
    TextureMappingSurfaceSamplerCache cache;
    SurfaceColorSourceResolverCache source_cache;
    TextureMappingSurfaceSamplerOptions options;
    options.sampling_resolution_mm = 0.08;
    options.line_width_mm = 0.95;
    const std::array<double, 8> planes {{0.2, 0.7, 1.0, 1.0 - 5e-6, 1.0 + 5e-6, 1.8, 0.7, 0.2}};
    const std::array<double, 9> coordinates {{-0.2, 0., 0.2, 1.5, 2., 2.2, 4., 6., 6.2}};
    size_t hits = 0, misses = 0, errors = 0;
    for (size_t plane = 0; plane < planes.size(); ++plane) {
        CAPTURE(plane, planes[plane]);
        Layer *layer = plane == 0 ? fixture.layer :
            cache_test_layer(*fixture.printed, plane + 1, planes[plane]);
        LayerRegion &region = cache_test_region(*fixture.printed, *layer, "first-source");
        auto context = context_for_field();
        context.layer_index = layer->id();
        // Reuse both source snapshots and the double-precision geometry across
        // ascending, descending, and repeated slicing planes.
        TextureMappingSurfaceSampler direct(*fixture.printed, region, options);
        TextureMappingSurfaceSampler cached(*fixture.printed, region, options, &source_cache, &cache);
        TextureMappingLineWidthWeightField direct_field(*fixture.printed, region, context, options);
        TextureMappingLineWidthWeightField cached_field(*fixture.printed, region, context, options, &source_cache, &cache);
        REQUIRE(direct.ready());
        REQUIRE(cached.ready());
        REQUIRE(direct_field.ready());
        REQUIRE(cached_field.ready());
        CHECK(cache.size() == 1);
        CHECK(cached.source_count() == direct.source_count());
        CHECK(cached.segment_count() == direct.segment_count());
        CHECK(cached.print_z_mm() == direct.print_z_mm());
        CHECK(cached_field.source_count() == direct_field.source_count());
        CHECK(cached_field.segment_count() == direct_field.segment_count());
        CHECK(cached_field.sample_count() == direct_field.sample_count());
        for (double y : coordinates)
            for (double x : coordinates) {
                CAPTURE(x, y);
                const auto query = cache_test_query(*fixture.printed, *layer, Vec2d(x, y));
                require_same_cached_sample(cached.sample(query), direct.sample(query));
                const auto expected = direct_field.sample(query);
                require_same_cached_sample(cached_field.sample(query), expected);
                if (expected.outcome == TextureMappingSampleOutcome::Hit) ++hits;
                else if (expected.outcome == TextureMappingSampleOutcome::Miss) ++misses;
                else ++errors;
            }
        const auto known = cached_field.sample(cache_test_query(*fixture.printed, *layer, Vec2d(1.5, 1.5)));
        if (source_kind == 1)
            CHECK(known.outcome == TextureMappingSampleOutcome::Miss);
        else if (source_kind == 2) {
            CHECK(known.outcome == TextureMappingSampleOutcome::Error);
            CHECK(known.error == TextureMappingSampleError::MissingBackground);
        }
    }
    if (source_kind == 0) REQUIRE(hits > 0);
    if (source_kind == 1) { REQUIRE(hits > 0); REQUIRE(misses > 0); }
    if (source_kind == 2) REQUIRE(errors > 0);
}

TEST_CASE("Cross-layer source caches isolate transformed objects, regions and successive exports",
          "[texture-mapping][line-width-weight-field][cross-layer-cache]")
{
    FieldFixture fixture;
    fixture.object->volumes.front()->config.set("wall_loops", 2);
    ModelVolume *second = fixture.object->add_volume(make_cube(6, 6, 2));
    second->name = "second-source";
    second->set_offset(Vec3d(20., 0., 1.));
    second->set_rotation(Vec3d(0., 0., 0.21));
    second->set_scaling_factor(Vec3d(0.8, 1.2, 1.));
    second->config.set("wall_filament", int(fixture.zone_id));
    second->config.set("wall_loops", 3);
    REQUIRE(second->surface_color_data.replace_image_texture(
        constant_image(*second, {{0, 0, 255, 255}}), second->mesh().its));
    ModelInstance *scaled = fixture.object->add_instance();
    scaled->set_scaling_factor(Vec3d(1.7, 0.8, 1.));
    scaled->set_rotation(Vec3d(0., 0., 0.43));
    fixture.print.apply(fixture.model, fixture.config);
    REQUIRE(fixture.print.objects().size() == 2);
    TextureMappingSurfaceSamplerCache cache;
    const auto context = context_for_field();
    const auto box = second->mesh().bounding_box();
    const Vec3d second_face = second->get_matrix() * Vec3d(box.min.x(), box.center().y(), 0.);
    std::vector<TextureMappingRgbSampler> saved_samplers;
    std::vector<TextureMappingSurfaceSample> saved_queries;
    for (const PrintObject *read_only : fixture.print.objects()) {
        PrintObject &printed = *const_cast<PrintObject *>(read_only);
        Layer *layer = cache_test_layer(printed, 1, 0.2);
        for (const std::string name : {std::string("first-source"), std::string("second-source")}) {
            CAPTURE(name, printed.trafo_centered().matrix());
            LayerRegion &region = cache_test_region(printed, *layer, name);
            TextureMappingLineWidthWeightField direct(printed, region, context);
            TextureMappingLineWidthWeightField cached(printed, region, context, {}, nullptr, &cache);
            TextureMappingSurfaceSampler direct_surface(printed, region);
            TextureMappingSurfaceSampler cached_surface(printed, region, {}, nullptr, &cache);
            REQUIRE(direct.ready());
            REQUIRE(cached.ready());
            REQUIRE(direct_surface.ready());
            REQUIRE(cached_surface.ready());
            REQUIRE(cached.source_count() == 1);
            CHECK(cached.segment_count() == direct.segment_count());
            CHECK(cached.sample_count() == direct.sample_count());
            CHECK(cached_surface.segment_count() == direct_surface.segment_count());
            const auto query = cache_test_query(printed, *layer, name == "first-source" ?
                Vec2d(0., 1.) : second_face.head<2>().eval());
            require_same_cached_sample(cached.sample(query), direct.sample(query));
            const auto strict = cached_surface.sample(query);
            require_same_cached_sample(strict, direct_surface.sample(query));
            REQUIRE(strict.outcome == TextureMappingSampleOutcome::Hit);
            const SolverColorRGB expected = name == "first-source" ?
                SolverColorRGB{{1.f, 0.f, 0.f}} : SolverColorRGB{{0.f, 0.f, 1.f}};
            for (size_t channel = 0; channel < expected.size(); ++channel)
                CHECK(strict.rgb[channel] == Approx(expected[channel]).margin(1e-6));
            saved_samplers.push_back(cached_surface.rgb_sampler());
            saved_queries.push_back(query);
        }
    }
    // A new Print changes both the source data and its geometry. Reusing the
    // adapter must bind the new immutable export, without invalidating the
    // already owned snapshots from the previous one.
    FieldFixture next_export;
    next_export.object->config.set("extruder", 2);
    next_export.object->volumes.front()->set_scaling_factor(Vec3d(0.7, 1.3, 1.));
    next_export.apply();
    TextureMappingSurfaceSampler direct(*next_export.printed, next_export.region_for("first-source"));
    TextureMappingSurfaceSampler reused(*next_export.printed, next_export.region_for("first-source"), {}, nullptr, &cache);
    TextureMappingSurfaceSamplerCache fresh_cache;
    TextureMappingSurfaceSampler fresh(*next_export.printed, next_export.region_for("first-source"), {}, nullptr, &fresh_cache);
    REQUIRE(direct.ready()); REQUIRE(reused.ready()); REQUIRE(fresh.ready());
    CHECK(cache.size() == 1);
    CHECK(reused.segment_count() == direct.segment_count());
    const auto next_box = next_export.object->volumes.front()->mesh().bounding_box();
    const Vec3d next_face = next_export.object->volumes.front()->get_matrix() *
        Vec3d(next_box.min.x(), next_box.center().y(), 0.);
    const auto query = cache_test_query(*next_export.printed, *next_export.layer, next_face.head<2>());
    const auto new_color = reused.sample(query);
    require_same_cached_sample(new_color, direct.sample(query));
    require_same_cached_sample(new_color, fresh.sample(query));
    REQUIRE(new_color.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(new_color.rgb[2] == Approx(1.f));
    for (size_t index = 0; index < saved_samplers.size(); ++index) {
        const auto old_color = saved_samplers[index](saved_queries[index]);
        REQUIRE(old_color.outcome == TextureMappingSampleOutcome::Hit);
        CHECK(old_color.rgb[index % 2 == 0 ? 0 : 2] == Approx(1.f));
    }
}

TEST_CASE("Warm cross-layer source caches keep resource guards and cancellation active",
          "[texture-mapping][line-width-weight-field][cross-layer-cache]")
{
    FieldFixture fixture;
    fixture.apply();
    TextureMappingSurfaceSamplerCache cache;
    auto &region = fixture.region_for("first-source");
    const auto context = context_for_field();
    TextureMappingLineWidthWeightField warm(*fixture.printed, region, context, {}, nullptr, &cache);
    REQUIRE(warm.ready());
    const auto query = fixture.query(0., 1.);
    CHECK(warm.sample(query).component_channels == 2);
    auto dither_context = context;
    dither_context.solver_options.dithering_enabled = true;
    dither_context.ordered_bayer = TextureMappingOrderedBayerOptions{};
    TextureMappingLineWidthWeightField direct_dither(*fixture.printed, region, dither_context);
    TextureMappingLineWidthWeightField cached_dither(*fixture.printed, region, dither_context, {}, nullptr, &cache);
    REQUIRE(direct_dither.ready()); REQUIRE(cached_dither.ready());
    require_same_cached_sample(cached_dither.sample(query), direct_dither.sample(query));
    CHECK(cached_dither.sample(query).component_channels == 0);
    CHECK((cached_dither.sample(query).rgb == SolverColorRGB{{1.f, 0.f, 0.f}}));
    TextureMappingSurfaceSamplerOptions limited;
    limited.max_segments = 1;
    TextureMappingSurfaceSampler direct(*fixture.printed, region, limited);
    TextureMappingSurfaceSampler cached(*fixture.printed, region, limited, nullptr, &cache);
    CHECK(cached.status() == direct.status());
    CHECK(cached.status() == TextureMappingSurfaceSamplerStatus::ResourceLimitExceeded);
    limited = {};
    limited.max_weight_field_samples = 1;
    TextureMappingLineWidthWeightField direct_field(*fixture.printed, region, context, limited);
    TextureMappingLineWidthWeightField cached_field(*fixture.printed, region, context, limited, nullptr, &cache);
    CHECK(cached_field.status() == direct_field.status());
    CHECK(cached_field.status() == TextureMappingSurfaceSamplerStatus::ResourceLimitExceeded);
    fixture.print.cancel();
    REQUIRE_THROWS_AS(TextureMappingLineWidthWeightField(
        *fixture.printed, region, context, {}, nullptr, &cache), CanceledException);
}


TEST_CASE("Volume-only RGBA source caching preserves adaptive leaves and alpha background across layers",
          "[texture-mapping][line-width-weight-field][cross-layer-cache]")
{
    FieldFixture fixture(false);
    ModelVolume &volume = *fixture.object->volumes.front();
    RgbaFacetsData facets;
    facets.metadata_json = R"({"background_color":"#0000FFFF"})";
    const auto append_code = [&facets](unsigned code) {
        for (unsigned bit = 0; bit < 4; ++bit)
            facets.bitstream.push_back((code & (1u << bit)) != 0);
    };
    for (size_t triangle = 0; triangle < volume.mesh().its.indices.size(); ++triangle) {
        facets.triangles_to_split.push_back({int32_t(triangle), int32_t(facets.bitstream.size()),
                                             int32_t(facets.colors_rgba.size())});
        if (triangle == 8) {
            append_code(3);
            for (unsigned child = 0; child < 4; ++child) append_code(0);
            facets.colors_rgba.insert(facets.colors_rgba.end(),
                {0xFF000080u, 0xFF000000u, 0x0000FFFFu, 0xFF000080u});
        } else {
            append_code(0);
            facets.colors_rgba.push_back(0xFF000080u);
        }
    }
    REQUIRE(facets.valid());
    REQUIRE(volume.surface_color_data.replace_rgba_facets(facets, volume.mesh().its));
    fixture.apply();
    REQUIRE_FALSE(fixture.object->config.option("wall_filament"));
    TextureMappingSurfaceSamplerCache cache;
    const std::array<double, 4> planes {{0.2, 0.65, 1.0, 1.7}};
    for (size_t plane = 0; plane < planes.size(); ++plane) {
        CAPTURE(plane);
        Layer *layer = plane == 0 ? fixture.layer :
            cache_test_layer(*fixture.printed, plane + 1, planes[plane]);
        LayerRegion &region = cache_test_region(*fixture.printed, *layer, "first-source");
        auto context = context_for_field();
        context.layer_index = layer->id();
        TextureMappingSurfaceSampler direct(*fixture.printed, region);
        // No external SurfaceColorSourceResolverCache: this exercises the new
        // export cache's legacy volume-only compiled-source reuse.
        TextureMappingSurfaceSampler cached(*fixture.printed, region, {}, nullptr, &cache);
        TextureMappingLineWidthWeightField direct_field(*fixture.printed, region, context);
        TextureMappingLineWidthWeightField cached_field(*fixture.printed, region, context, {}, nullptr, &cache);
        REQUIRE(direct.ready()); REQUIRE(cached.ready());
        REQUIRE(direct_field.ready()); REQUIRE(cached_field.ready());
        CHECK(cache.size() == 1);
        CHECK(cached.segment_count() == direct.segment_count());
        CHECK(cached_field.sample_count() == direct_field.sample_count());
        for (double y : {0., 0.5, 1., 2., 3., 5., 6.})
            for (double x : {0., 0.5, 1., 2., 3., 5., 6.}) {
                CAPTURE(x, y);
                const auto query = cache_test_query(*fixture.printed, *layer, Vec2d(x, y));
                require_same_cached_sample(cached.sample(query), direct.sample(query));
                require_same_cached_sample(cached_field.sample(query), direct_field.sample(query));
            }
        const auto known = cached.sample(cache_test_query(*fixture.printed, *layer, Vec2d(2., 3.)));
        REQUIRE(known.outcome == TextureMappingSampleOutcome::Hit);
        CHECK(known.rgb[0] == Approx(128.f / 255.f));
        CHECK(known.rgb[1] == Approx(0.f));
        CHECK(known.rgb[2] == Approx(127.f / 255.f));
    }
    REQUIRE(volume.surface_color_data.rgba_facets());
    CHECK(*volume.surface_color_data.rgba_facets() == facets);
}

namespace {
TextureMappingOffsetContext clipped_boundary_context()
{
    TextureMappingOffsetContext context = context_for_field();
    context.mode = TextureMappingSidewallExecutionMode::PerimeterPathV2;
    context.layer_index = 7;
    context.base_outer_width_mm = 0.42;
    context.maximum_outer_width_mm = 0.95;
    context.minimum_outer_width_mm = 0.32;
    context.sidewall_options.td_calibration_mode = TextureMappingTDCalibrationMode::None;
    context.sidewall_options.sampling_resolution_mm = 0.16f;
    context.sidewall_options.high_resolution_sampling = true;
    context.sidewall_options.protect_seams = true;
    context.sidewall_options.protect_small_perimeters = false;
    context.sidewall_options.protect_top_visible_walls = false;
    return context;
}

double exact_ring_distance_squared(const Polygon &ring, const Point &point)
{
    // Independent double projection oracle: do not round the closest point
    // back to an integer, as Polygon::on_boundary() does.
    double closest = std::numeric_limits<double>::infinity();
    const Vec2d p = point.cast<double>();
    for (size_t index = 0; index < ring.points.size(); ++index) {
        const Vec2d a = ring.points[index].cast<double>();
        const Vec2d b = ring.points[(index + 1) % ring.points.size()].cast<double>();
        const Vec2d edge = b - a;
        const double squared_length = edge.squaredNorm();
        const double t = squared_length > 0. ? std::clamp((p - a).dot(edge) / squared_length, 0., 1.) : 0.;
        closest = std::min(closest, (p - (a + t * edge)).squaredNorm());
    }
    return closest;
}

struct ClippedBoundaryWitnesses {
    size_t outside_contour = 0;
    size_t inside_hole = 0;
};

ClippedBoundaryWitnesses require_quantized_v2_result(
    const ExPolygon &source, const TextureMappingExPolygonResult &result)
{
    REQUIRE(result.report.outcome == TextureMappingGeometryOutcome::Modulated);
    REQUIRE_FALSE(result.report.used_fallback());
    REQUIRE(result.report.input_surface_count == 1);
    REQUIRE(result.report.modulated_surface_count == 1);
    REQUIRE(result.report.sampled_point_count > 0);
    REQUIRE_FALSE(result.expolygons.empty());
    double output_area = 0.;
    ClippedBoundaryWitnesses witnesses;
    for (const ExPolygon &polygon : result.expolygons) {
        REQUIRE(polygon.is_valid());
        REQUIRE(polygon.area() > 0.);
        CHECK(polygon.contour.is_counter_clockwise());
        output_area += polygon.area();
        const auto verify_ring = [&](const Polygon &ring) {
            for (const Point &point : ring.points) {
                if (source.contains(point, true))
                    continue;
                const double outer_distance = exact_ring_distance_squared(source.contour, point);
                double hole_distance = std::numeric_limits<double>::infinity();
                for (const Polygon &hole : source.holes)
                    hole_distance = std::min(hole_distance, exact_ring_distance_squared(hole, point));
                const double nearest = std::min(outer_distance, hole_distance);
                CAPTURE(point.x(), point.y(), outer_distance, hole_distance);
                REQUIRE(std::isfinite(nearest));
                CHECK(nearest > 0.);
                // This is one integer coordinate unit squared, not an mm
                // epsilon and not the V2 0.0001 mm geometry-domain tolerance.
                CHECK(nearest <= 1.);
                if (outer_distance <= hole_distance)
                    ++witnesses.outside_contour;
                else
                    ++witnesses.inside_hole;
            }
        };
        verify_ring(polygon.contour);
        for (const Polygon &hole : polygon.holes) {
            CHECK(hole.is_clockwise());
            verify_ring(hole);
        }
    }
    CHECK(output_area < source.area() * 0.99);
    CHECK((source.area() - output_area) * SCALING_FACTOR * SCALING_FACTOR > 0.1);
    return witnesses;
}
}

TEST_CASE("V2 retains real modulation when clipped circle vertices round just beyond the source boundary",
          "[texture-mapping][perimeter-path-v2][clip-rounding]")
{
    const bool with_hole = GENERATE(false, true);
    CAPTURE(with_hole);
    // Nearest-integer vertices of a 16-sided circle. An explicit protection
    // predicate below preserves this fixture's historical zero-inset patch.
    // Intersecting that rebuilt contour with these sloping source edges can
    // round an exact intersection just outside the original integer polygon.
    ExPolygon source(Polygon(Points {
        {370000, 0}, {341835, 141593}, {261630, 261630}, {141593, 341835},
        {0, 370000}, {-141593, 341835}, {-261630, 261630}, {-341835, 141593},
        {-370000, 0}, {-341835, -141593}, {-261630, -261630}, {-141593, -341835},
        {0, -370000}, {141593, -341835}, {261630, -261630}, {341835, -141593}
    }));
    if (with_hole) {
        // A smaller clockwise circle, rotated before integer quantization.
        // Its clipped hole boundary has the same rounding issue in the
        // opposite direction: a vertex can lie fractionally inside the void.
        source.holes.emplace_back(Points {
            {137677, -54305}, {106416, -102858}, {58953, -135752}, {2516, -147979},
            {-54305, -137677}, {-102858, -106416}, {-135752, -58953}, {-147979, -2516},
            {-137677, 54305}, {-106416, 102858}, {-58953, 135752}, {-2516, 147979},
            {54305, 137677}, {102858, 106416}, {135752, 58953}, {147979, 2516}
        });
        REQUIRE(source.holes.front().is_clockwise());
    }
    const auto context = clipped_boundary_context();
    const auto target = TextureMappingRgbSampleResult::component_hit({{0.2f, 0.8f, 0.f, 0.f}}, 2);
    TextureMappingSurfaceSample query;
    query.layer_index = context.layer_index;
    const auto inset = texture_mapping_surface_inset_mm(context, query, target);
    REQUIRE(inset.has_value());
    REQUIRE(*inset == Approx(0.4725f).margin(1e-6f));
    TextureMappingProtection explicit_protection;
    explicit_protection.predicate = [](const TextureMappingSurfaceSample &sample) {
        const double anchor_distance = std::min(sample.distance_along_boundary_mm,
            sample.boundary_length_mm - sample.distance_along_boundary_mm);
        return anchor_distance <= 0.95 ? TextureMappingProtectionDecision::Protect :
                                         TextureMappingProtectionDecision::Allow;
    };
    size_t calls = 0;
    const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const TextureMappingSurfaceSample &) {
            ++calls;
            return target;
        }, explicit_protection);
    REQUIRE(calls > 0);
    const auto witnesses = require_quantized_v2_result(source, result);
    // This positive witness proves the test reaches the corrected boundary
    // path; merely accepting an unchanged/source fallback cannot pass.
    CHECK(witnesses.outside_contour > 0);
    if (with_hole)
        CHECK(witnesses.inside_hole > 0);
    else
        CHECK(witnesses.inside_hole == 0);
    REQUIRE(result.expolygons.size() == 1);
    CHECK(result.expolygons.front().holes.size() == (with_hole ? 1u : 0u));
}

namespace {
ExPolygon uniform_v2_closed_boundary(bool with_hole)
{
    const auto ring = [](double radius) {
        Points points;
        for (size_t index = 0; index < 64; ++index) {
            const double angle = 2. * double(PI) * double(index) / 64.;
            points.emplace_back(Point::new_scale(radius * std::cos(angle), radius * std::sin(angle)));
        }
        return Polygon(std::move(points));
    };
    ExPolygon source(ring(6.));
    source.contour.make_counter_clockwise();
    if (with_hole) {
        Polygon hole = ring(2.);
        hole.make_clockwise();
        source.holes.emplace_back(std::move(hole));
    }
    return source;
}
}

TEST_CASE("V2 closed contours keep constant target inset despite the legacy seam protection flag",
          "[texture-mapping][perimeter-path-v2][v2-no-implicit-seam]")
{
    const bool with_hole = GENERATE(false, true);
    CAPTURE(with_hole);
    const ExPolygon source = uniform_v2_closed_boundary(with_hole);
    auto context = clipped_boundary_context();
    context.base_outer_width_mm = 0.95;
    REQUIRE(context.sidewall_options.protect_seams);
    const auto target = TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);
    size_t calls = 0, boundary_starts = 0;
    const auto protected_flag = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const TextureMappingSurfaceSample &sample) {
            ++calls;
            if (sample.distance_along_boundary_mm == 0.)
                ++boundary_starts;
            return target;
        });
    REQUIRE(protected_flag.report.outcome == TextureMappingGeometryOutcome::Modulated);
    REQUIRE_FALSE(protected_flag.report.used_fallback());
    REQUIRE(protected_flag.expolygons.size() == 1);
    REQUIRE(protected_flag.expolygons.front().holes.size() == (with_hole ? 1u : 0u));
    CHECK(calls == protected_flag.report.sampled_point_count);
    CHECK(boundary_starts == (with_hole ? 2u : 1u));

    context.sidewall_options.protect_seams = false;
    const auto no_flag = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const TextureMappingSurfaceSample &) { return target; });
    CHECK(no_flag.report.outcome == protected_flag.report.outcome);
    CHECK(no_flag.report.sampled_point_count == protected_flag.report.sampled_point_count);
    CHECK(no_flag.expolygons == protected_flag.expolygons);
    const auto check_uniform_inset = [&](const Polygon &ring) {
        for (const Point &point : ring.points) {
            double nearest_squared = exact_ring_distance_squared(source.contour, point);
            for (const Polygon &hole : source.holes)
                nearest_squared = std::min(nearest_squared, exact_ring_distance_squared(hole, point));
            const double distance_mm = std::sqrt(nearest_squared) * SCALING_FACTOR;
            CAPTURE(point.x(), point.y(), distance_mm);
            // Includes the complete closed ring and its former arbitrary anchor.
            // Permit only the existing 0.006 mm contour simplification budget.
            CHECK(distance_mm == Approx(0.63).margin(0.007));
        }
    };
    const ExPolygon &mapped = protected_flag.expolygons.front();
    REQUIRE(mapped.is_valid());
    CHECK(mapped.area() > 0.);
    CHECK(mapped.area() < source.area() * 0.85);
    check_uniform_inset(mapped.contour);
    for (const Polygon &hole : mapped.holes) {
        CHECK(hole.is_clockwise());
        check_uniform_inset(hole);
    }
}

TEST_CASE("V2 explicit protection remains effective after removing the implicit ring anchor",
          "[texture-mapping][perimeter-path-v2][v2-no-implicit-seam][protection]")
{
    const ExPolygon source = uniform_v2_closed_boundary(false);
    auto context = clipped_boundary_context();
    context.base_outer_width_mm = 0.95;
    const ExPolygons masks { ExPolygon(Polygon(Points {
        Point::new_scale(5.5, -1.5), Point::new_scale(6.5, -1.5),
        Point::new_scale(6.5, 1.5), Point::new_scale(5.5, 1.5) })) };
    TextureMappingProtection protection;
    SECTION("An explicit seam mask still protects its boundary patch") {
        protection.seam_mask = &masks;
    }
    SECTION("An explicit top-visible mask still protects its boundary patch") {
        context.sidewall_options.protect_top_visible_walls = true;
        protection.top_visible_wall_mask = &masks;
    }
    SECTION("An explicit small-perimeter mask still protects its boundary patch") {
        context.sidewall_options.protect_small_perimeters = true;
        protection.small_perimeter_mask = &masks;
    }
    SECTION("A protection predicate still protects its boundary patch") {
        protection.predicate = [&](const TextureMappingSurfaceSample &sample) {
            return masks.front().contains(sample.local_point_scaled, true) ?
                TextureMappingProtectionDecision::Protect : TextureMappingProtectionDecision::Allow;
        };
    }
    SECTION("A sampler cancellation propagates at the original boundary start") {
        size_t calls = 0;
        REQUIRE_THROWS_AS(texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const TextureMappingSurfaceSample &sample) -> TextureMappingRgbSampleResult {
                ++calls;
                CHECK(sample.distance_along_boundary_mm == 0.);
                throw CanceledException();
            }), CanceledException);
        CHECK(calls == 1);
        return;
    }
    const auto target = TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);
    size_t calls = 0;
    const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const TextureMappingSurfaceSample &sample) {
            ++calls;
            CHECK_FALSE(masks.front().contains(sample.local_point_scaled, true));
            return target;
        }, protection);
    REQUIRE(result.report.outcome == TextureMappingGeometryOutcome::Modulated);
    REQUIRE_FALSE(result.report.used_fallback());
    REQUIRE(result.expolygons.size() == 1);
    CHECK(calls > 0);
    CHECK(calls < result.report.sampled_point_count);
    const ExPolygon &mapped = result.expolygons.front();
    REQUIRE(mapped.is_valid());
    CHECK(mapped.contains(Point::new_scale(6., 0.), true));
    CHECK_FALSE(mapped.contains(Point::new_scale(-6., 0.), true));
    CHECK(mapped.area() < source.area());
    size_t opposite_samples = 0;
    for (const Point &point : mapped.contour.points) {
        if (unscale<double>(point.x()) >= -4.)
            continue;
        ++opposite_samples;
        CHECK(std::sqrt(exact_ring_distance_squared(source.contour, point)) * SCALING_FACTOR ==
              Approx(0.63).margin(0.007));
    }
    CHECK(opposite_samples > 0);
}

TEST_CASE("V2 top protection tests the reference wall centerline while sampling the source boundary",
          "[texture-mapping][perimeter-path-v2][v2-top-protection][protection]")
{
    const bool with_hole = GENERATE(false, true);
    CAPTURE(with_hole);
    const ExPolygon source = uniform_v2_closed_boundary(with_hole);
    auto context = clipped_boundary_context();
    context.base_outer_width_mm = 0.95;
    context.sidewall_options.protect_top_visible_walls = true;
    const auto target = TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);

    double exposed_depth_mm = 0.20;
    bool centerline_exposed = false;
    SECTION("A narrow exposed strip on a sloping wall still receives the image") {}
    SECTION("A ledge wider than half the reference wall remains protected") {
        exposed_depth_mm = 0.80;
        centerline_exposed = true;
    }
    const ExPolygons upper = offset_ex(ExPolygons{source}, float(-scale_(exposed_depth_mm)));
    REQUIRE_FALSE(upper.empty());
    const ExPolygons visible = diff_ex(ExPolygons{source}, upper);
    REQUIRE_FALSE(visible.empty());
    TextureMappingProtection protection;
    protection.top_visible_wall_mask = &visible;

    // Explicit core masks retain their boundary-query behavior unless the
    // production caller opts in to a reference-centerline offset.
    size_t boundary_mask_calls = 0;
    const auto boundary_mask = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const TextureMappingSurfaceSample &) {
            ++boundary_mask_calls;
            return target;
        }, protection);
    CHECK(boundary_mask_calls == 0);
    CHECK(boundary_mask.report.outcome == TextureMappingGeometryOutcome::Unchanged);
    CHECK(boundary_mask.expolygons == ExPolygons{source});

    protection.top_visible_wall_centerline_offset_mm = 0.5 * context.base_outer_width_mm;
    size_t calls = 0, hole_calls = 0;
    const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const TextureMappingSurfaceSample &sample) {
            ++calls;
            hole_calls += sample.boundary_kind == TextureMappingBoundaryKind::Hole;
            double source_distance_squared = exact_ring_distance_squared(source.contour, sample.local_point_scaled);
            for (const Polygon &hole : source.holes)
                source_distance_squared = std::min(source_distance_squared,
                                                   exact_ring_distance_squared(hole, sample.local_point_scaled));
            // Only the protection lookup moves inward. Colors must continue
            // to query the original mesh boundary, including hole boundaries.
            CHECK(source_distance_squared <= 1.);
            return target;
        }, protection);
    REQUIRE_FALSE(result.report.used_fallback());
    if (centerline_exposed) {
        CHECK(calls == 0);
        CHECK(result.report.outcome == TextureMappingGeometryOutcome::Unchanged);
        CHECK(result.expolygons == ExPolygons{source});
    } else {
        CHECK(calls > 0);
        CHECK((hole_calls > 0) == with_hole);
        REQUIRE(result.report.outcome == TextureMappingGeometryOutcome::Modulated);
        REQUIRE(result.expolygons.size() == 1);
        CHECK(result.expolygons.front().area() < source.area());
        context.sidewall_options.protect_top_visible_walls = false;
        const auto unprotected = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const TextureMappingSurfaceSample &) { return target; });
        CHECK(result.expolygons == unprotected.expolygons);
    }
}

TEST_CASE("V2 top protection follows the reference centerline miter at a corner",
          "[texture-mapping][perimeter-path-v2][v2-top-protection][protection]")
{
    const ExPolygon source(Polygon(Points{
        Point::new_scale(0., 0.), Point::new_scale(10., 0.),
        Point::new_scale(10., 10.), Point::new_scale(0., 10.)}));
    const ExPolygon upper(Polygon(Points{
        Point::new_scale(0.4, 0.4), Point::new_scale(9.6, 0.4),
        Point::new_scale(9.6, 9.6), Point::new_scale(0.4, 9.6)}));
    const ExPolygons visible = diff_ex(ExPolygons{source}, ExPolygons{upper});
    REQUIRE_FALSE(visible.empty());
    auto context = clipped_boundary_context();
    context.base_outer_width_mm = 0.95;
    // The protection reference stays fixed even when requested modulation is small.
    context.global_strength = 0.25;
    context.sidewall_options.protect_top_visible_walls = true;
    TextureMappingProtection protection;
    protection.top_visible_wall_mask = &visible;
    protection.top_visible_wall_centerline_offset_mm = 0.475;
    std::array<bool, 4> sampled_corners{};
    size_t calls = 0;
    const auto target = TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);
    const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const TextureMappingSurfaceSample &sample) {
            ++calls;
            CHECK(exact_ring_distance_squared(source.contour, sample.local_point_scaled) <= 1.);
            for (size_t corner = 0; corner < source.contour.points.size(); ++corner)
                if (sample.local_point_scaled == source.contour.points[corner])
                    sampled_corners[corner] = true;
            return target;
        }, protection);
    // At (10,10), the reference miter is (9.525,9.525), which is covered.
    // Moving along only either adjacent edge normal would leave the query
    // in the exposed strip and incorrectly suppress this corner's image.
    CHECK(calls == result.report.sampled_point_count);
    for (bool sampled : sampled_corners)
        CHECK(sampled);
    REQUIRE(result.report.outcome == TextureMappingGeometryOutcome::Modulated);
    REQUIRE_FALSE(result.report.used_fallback());
    REQUIRE(result.expolygons.size() == 1);
    CHECK(result.expolygons.front().area() < source.area());
}

namespace {
using V2SampleTrace = std::vector<std::array<int64_t, 5>>;

void record_v2_sample(V2SampleTrace &trace, const TextureMappingSurfaceSample &sample)
{
    trace.push_back({sample.local_point_scaled.x(), sample.local_point_scaled.y(), int64_t(sample.boundary_index),
                     int64_t(sample.sample_index), int64_t(sample.layer_index)});
}

void require_recovered_v2_geometry(const ExPolygon &source, const TextureMappingExPolygonResult &result)
{
    REQUIRE_FALSE(result.report.used_fallback());
    REQUIRE(result.report.input_surface_count == 1);
    REQUIRE_FALSE(result.expolygons.empty());
    double output_area = 0.;
    for (const ExPolygon &polygon : result.expolygons) {
        REQUIRE(polygon.is_valid());
        REQUIRE(std::isfinite(polygon.area()));
        REQUIRE(polygon.area() > 0.);
        CHECK(polygon.contour.is_counter_clockwise());
        output_area += polygon.area();
        const auto contained_ring = [&](const Polygon &ring) {
            for (const Point &point : ring.points) {
                if (source.contains(point, true)) continue;
                double distance_squared = exact_ring_distance_squared(source.contour, point);
                for (const Polygon &hole : source.holes)
                    distance_squared = std::min(distance_squared, exact_ring_distance_squared(hole, point));
                CHECK(distance_squared <= 1.);
            }
        };
        contained_ring(polygon.contour);
        for (const Polygon &hole : polygon.holes) {
            CHECK(hole.is_clockwise());
            contained_ring(hole);
        }
    }
    CHECK(output_area >= .1 * source.area());
    CHECK(output_area <= 1.0005 * source.area());
}

TextureMappingOffsetContext thin_recovery_context()
{
    auto context = clipped_boundary_context();
    context.base_outer_width_mm = .95;
    // The Classic outer-wall center must still fit after texture modulation.
    context.printable_guard_distance_mm = .5 * context.base_outer_width_mm + .0001;
    return context;
}

ExPolygon v2_thin_neck_source()
{
    return ExPolygon(Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(10., 0.),
        Point::new_scale(10., 4.4), Point::new_scale(14., 4.4), Point::new_scale(14., 3.),
        Point::new_scale(18., 3.), Point::new_scale(18., 7.), Point::new_scale(14., 7.),
        Point::new_scale(14., 5.6), Point::new_scale(10., 5.6), Point::new_scale(10., 10.),
        Point::new_scale(0., 10.)}));
}

bool v2_contains(const ExPolygons &polygons, const Point &point)
{
    return std::any_of(polygons.begin(), polygons.end(), [&](const ExPolygon &polygon) { return polygon.contains(point, true); });
}

std::string v2_material_summary(const ExPolygons &material)
{
    std::string summary;
    for (const ExPolygon &part : material) {
        const BoundingBox box = get_extents(part.contour);
        const double area_mm2 = part.area() * SCALING_FACTOR * SCALING_FACTOR;
        summary += " area=" + std::to_string(area_mm2) +
            " bbox=(" + std::to_string(unscale<double>(box.min.x())) + "," + std::to_string(unscale<double>(box.min.y())) +
            ")-(" + std::to_string(unscale<double>(box.max.x())) + "," + std::to_string(unscale<double>(box.max.y())) + ")";
        if (area_mm2 < .01)
            for (const Point &point : part.contour.points)
                summary += " (" + std::to_string(unscale<double>(point.x())) + "," +
                    std::to_string(unscale<double>(point.y())) + ")";
    }
    return summary;
}

void check_same_v2_material(const ExPolygons &actual, const ExPolygons &expected)
{
    const auto actual_only = diff_ex(actual, expected);
    const auto expected_only = diff_ex(expected, actual);
    const double actual_only_mm2 = area(actual_only) * SCALING_FACTOR * SCALING_FACTOR;
    const double expected_only_mm2 = area(expected_only) * SCALING_FACTOR * SCALING_FACTOR;
    const std::string actual_only_geometry = v2_material_summary(actual_only);
    const std::string expected_only_geometry = v2_material_summary(expected_only);
    CAPTURE(actual_only_mm2, expected_only_mm2, actual_only_geometry, expected_only_geometry);
    // Integer clipping can round a crossing onto either adjacent grid point.
    // Permit one coordinate unit at a boundary, while retaining the raw diff
    // diagnostics and rejecting any finite material gap or added support patch.
    const auto actual_outside_grid = diff_ex(actual,
        offset_ex(expected, 1.f, Slic3r::ClipperLib::jtMiter, DefaultMiterLimit));
    const auto expected_outside_grid = diff_ex(expected,
        offset_ex(actual, 1.f, Slic3r::ClipperLib::jtMiter, DefaultMiterLimit));
    CHECK((actual_only.empty() || actual_outside_grid.empty()));
    CHECK((expected_only.empty() || expected_outside_grid.empty()));
}
}

TEST_CASE("V2 thin needles keep a printable outer-wall center after maximum requested shrinkage",
          "[texture-mapping][perimeter-path-v2][thin-region-recovery]")
{
    const double side = GENERATE(1.27, 1.73);
    CAPTURE(side);
    const ExPolygon source(Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(side, 0.),
                                         Point::new_scale(side, side), Point::new_scale(0., side)}));
    const auto context = thin_recovery_context();
    const auto target = TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);
    V2SampleTrace trace;
    const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const auto &sample) { record_v2_sample(trace, sample); return target; });
    require_recovered_v2_geometry(source, result);
    REQUIRE(result.expolygons.size() == 1);
    CHECK(result.report.recovered_surface_count == 1);
    CHECK(result.report.sampled_point_count == trace.size());
    REQUIRE_FALSE(trace.empty());
    const auto centers = offset_ex(result.expolygons, -scale_(*context.printable_guard_distance_mm));
    REQUIRE(centers.size() == 1);
    CHECK(centers.front().contains(Point::new_scale(.5 * side, .5 * side), true));
    auto sorted = trace;
    std::sort(sorted.begin(), sorted.end());
    CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
}

TEST_CASE("V2 locally restores a thin neck and its appendage while the wide body remains modulated",
          "[texture-mapping][perimeter-path-v2][thin-region-recovery]")
{
    const ExPolygon source = v2_thin_neck_source();
    const auto context = thin_recovery_context();
    const auto target = TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);
    auto candidate_context = context;
    candidate_context.printable_guard_distance_mm.reset();
    const auto candidate = texture_mapping_modulate_expolygon_perimeter_path_v2(source, candidate_context,
        [&](const auto &) { return target; });
    REQUIRE_FALSE(candidate.report.used_fallback());
    V2SampleTrace trace;
    const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const auto &sample) { record_v2_sample(trace, sample); return target; });
    require_recovered_v2_geometry(source, result);
    REQUIRE(result.report.outcome == TextureMappingGeometryOutcome::Modulated);
    REQUIRE(result.expolygons.size() == 1);
    CHECK(result.report.recovered_surface_count == 1);
    check_same_v2_material(result.thin_recovery_material, diff_ex(result.expolygons, candidate.expolygons));
    CHECK(intersection_ex(result.thin_recovery_material, candidate.expolygons).empty());
    CHECK(result.report.sampled_point_count == trace.size());
    const ExPolygon &mapped = result.expolygons.front();
    CHECK_FALSE(mapped.contains(Point::new_scale(.2, 5.), true));
    CHECK(mapped.contains(Point::new_scale(1., 5.), true));
    CHECK(mapped.area() < .95 * source.area());
    const auto centers = offset_ex(result.expolygons, -scale_(*context.printable_guard_distance_mm));
    REQUIRE(centers.size() == 1);
    const auto connected = std::find_if(centers.begin(), centers.end(), [&](const ExPolygon &polygon) {
        return polygon.contains(Point::new_scale(5., 5.), true) &&
               polygon.contains(Point::new_scale(12., 5.), true) &&
               polygon.contains(Point::new_scale(16., 5.), true);
    });
    CHECK(connected != centers.end());
    // Preserve the actual body/neck center connection. Original centers at
    // the body's outer shoulder may legitimately move with the requested inset.
    const auto original_centers = offset_ex(ExPolygons{source}, -scale_(*context.printable_guard_distance_mm));
    for (const Point &probe : Points{Point::new_scale(9., 5.), Point::new_scale(9.5, 5.),
                                    Point::new_scale(10., 5.), Point::new_scale(10.5, 5.), Point::new_scale(11., 5.)}) {
        REQUIRE(v2_contains(original_centers, probe));
        CAPTURE(probe.x(), probe.y());
        CHECK(v2_contains(centers, probe));
    }
}

TEST_CASE("V2 recovery retains holes explicit protection and separate source ownership",
          "[texture-mapping][perimeter-path-v2][thin-region-recovery][protection]")
{
    ExPolygon ring(Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(12., 0.),
                                  Point::new_scale(12., 12.), Point::new_scale(0., 12.)}));
    ring.holes.emplace_back(Points{Point::new_scale(1.2, 3.), Point::new_scale(1.2, 9.),
                                  Point::new_scale(5., 9.), Point::new_scale(5., 3.)});
    REQUIRE(ring.holes.front().is_clockwise());
    ExPolygon needle(Polygon(Points{Point::new_scale(20., 0.), Point::new_scale(21.73, 0.),
                                    Point::new_scale(21.73, 1.73), Point::new_scale(20., 1.73)}));
    SurfaceCollection sources;
    sources.set(ExPolygons{ring, needle}, stInternal);
    sources.surfaces[0].thickness = .2;
    sources.surfaces[0].extra_perimeters = 3;
    const auto context = thin_recovery_context();
    TextureMappingProtection protection;
    protection.predicate = [](const TextureMappingSurfaceSample &sample) {
        return unscale<double>(sample.local_point_scaled.x()) <= .0001 ?
               TextureMappingProtectionDecision::Protect : TextureMappingProtectionDecision::Allow;
    };
    const auto target = TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);
    size_t calls = 0;
    const auto result = texture_mapping_modulate_surfaces_perimeter_path_v2(sources, context,
        [&](const TextureMappingSurfaceSample &sample) {
            ++calls;
            CHECK(unscale<double>(sample.local_point_scaled.x()) > .0001);
            return target;
        }, protection);
    REQUIRE_FALSE(result.report.used_fallback());
    CHECK(result.report.input_surface_count == 2);
    CHECK(result.report.recovered_surface_count == 2);
    REQUIRE_FALSE(result.thin_recovery_material.empty());
    CHECK_FALSE(v2_contains(result.thin_recovery_material, Point::new_scale(16., 6.)));
    for (const ExPolygon &material : result.thin_recovery_material)
        for (const Point &point : material.contour.points)
            CHECK((ring.contains(point, true) || needle.contains(point, true)));
    CHECK(calls < result.report.sampled_point_count);
    REQUIRE(result.surfaces.surfaces.size() == 2);
    for (size_t index = 0; index < 2; ++index) {
        const auto &surface = result.surfaces.surfaces[index];
        CHECK(surface.surface_type == sources.surfaces[index].surface_type);
        CHECK(surface.thickness == sources.surfaces[index].thickness);
        CHECK(surface.extra_perimeters == sources.surfaces[index].extra_perimeters);
        for (const Point &point : surface.expolygon.contour.points)
            CHECK(sources.surfaces[index].expolygon.contains(point, true));
        CHECK(surface.area() >= .1 * sources.surfaces[index].area());
        CHECK(surface.area() <= 1.0005 * sources.surfaces[index].area());
    }
    const ExPolygon &mapped = result.surfaces.surfaces.front().expolygon;
    REQUIRE(mapped.holes.size() == 1);
    CHECK(mapped.holes.front().is_clockwise());
    CHECK(mapped.contains(Point::new_scale(0., 6.), true));
    CHECK_FALSE(mapped.contains(Point::new_scale(1.3, 6.), true));
    CHECK_FALSE(mapped.contains(Point::new_scale(3., 6.), true));
    CHECK_FALSE(mapped.contains(Point::new_scale(11.8, 6.), true));
    const auto centers = offset_ex(ExPolygons{mapped}, -scale_(*context.printable_guard_distance_mm));
    CHECK(v2_contains(centers, Point::new_scale(.6, 6.)));
}

TEST_CASE("V2 thin recovery keeps ordinary wide-ring modulation and one-pass color samples",
          "[texture-mapping][perimeter-path-v2][thin-region-recovery]")
{
    const bool with_hole = GENERATE(false, true);
    const ExPolygon source = uniform_v2_closed_boundary(with_hole);
    auto context = thin_recovery_context();
    const auto target = TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);
    V2SampleTrace control_trace, recovered_trace;
    context.printable_guard_distance_mm.reset();
    const auto control = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const auto &sample) { record_v2_sample(control_trace, sample); return target; });
    context.printable_guard_distance_mm = .5 * context.base_outer_width_mm + .0001;
    const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const auto &sample) { record_v2_sample(recovered_trace, sample); return target; });
    require_recovered_v2_geometry(source, result);
    REQUIRE(result.report.outcome == TextureMappingGeometryOutcome::Modulated);
    CHECK(recovered_trace == control_trace);
    CHECK(result.report.sampled_point_count == control.report.sampled_point_count);
    CHECK(result.expolygons == control.expolygons);
    CHECK(result.report.recovered_surface_count == 0);
    CHECK(result.expolygons.front().area() < .85 * source.area());
    for (const auto &polygon : result.expolygons) {
        for (const Point &point : polygon.contour.points)
            CHECK(std::sqrt(exact_ring_distance_squared(source.contour, point)) * SCALING_FACTOR ==
                  Approx(.63).margin(.007));
    }
}

TEST_CASE("V2 thin recovery preserves color misses explicit protection and sampling failures",
          "[texture-mapping][perimeter-path-v2][thin-region-recovery][protection]")
{
    const ExPolygon source = v2_thin_neck_source();
    auto context = thin_recovery_context();
    const ExPolygons inherited {ExPolygon(Polygon(Points{Point::new_scale(10., 4.6), Point::new_scale(14., 4.6),
                                                         Point::new_scale(14., 5.4), Point::new_scale(10., 5.4)}))};
    context.inherited_thin_recovery = &inherited;
    SECTION("A missed source leaves its complete original geometry") {
        size_t calls = 0;
        const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { ++calls; return TextureMappingRgbSampleResult::miss(); });
        REQUIRE_FALSE(result.report.used_fallback());
        CHECK(result.report.outcome == TextureMappingGeometryOutcome::Unchanged);
        CHECK(result.expolygons == ExPolygons{source});
        CHECK(result.thin_recovery_material.empty());
        CHECK(result.report.recovered_surface_count == 0);
        CHECK(result.report.sampled_point_count == calls);
    }
    SECTION("An explicitly protected source never requests color or geometry shrinkage") {
        size_t calls = 0;
        TextureMappingProtection protection;
        protection.predicate = [](const auto &) { return TextureMappingProtectionDecision::Protect; };
        const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { ++calls; return TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2); }, protection);
        REQUIRE_FALSE(result.report.used_fallback());
        CHECK(result.report.outcome == TextureMappingGeometryOutcome::Unchanged);
        CHECK(result.expolygons == ExPolygons{source});
        CHECK(result.thin_recovery_material.empty());
        CHECK(result.report.recovered_surface_count == 0);
        CHECK(calls == 0);
        CHECK(result.report.sampled_point_count > 0);
    }
    SECTION("Zero global strength stops incoming support that the unchanged source already covers") {
        context.global_strength = 0.;
        const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { return TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2); });
        REQUIRE_FALSE(result.report.used_fallback());
        CHECK(result.report.outcome == TextureMappingGeometryOutcome::Unchanged);
        CHECK(result.expolygons == ExPolygons{source});
        CHECK(result.thin_recovery_material.empty());
        CHECK(result.report.recovered_surface_count == 0);
    }
    SECTION("Sampler cancellation and allocation failures still propagate on the first sample") {
        const bool canceled = GENERATE(false, true);
        size_t calls = 0;
        const auto run = [&] { return texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) -> TextureMappingRgbSampleResult {
                ++calls;
                if (canceled) throw CanceledException();
                throw std::bad_alloc();
            }); };
        if (canceled) CHECK_THROWS_AS(run(), CanceledException);
        else CHECK_THROWS_AS(run(), std::bad_alloc);
        CHECK(calls == 1);
    }
}

TEST_CASE("V2 inherited thin recovery supports lower layers without expanding across material boundaries",
          "[texture-mapping][perimeter-path-v2][thin-region-recovery][cross-layer-recovery]")
{
    auto context = thin_recovery_context();
    const auto target = TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);
    SECTION("An upper thin appendage has a supported lower wall and repeated inheritance is idempotent") {
        const ExPolygon upper_source = v2_thin_neck_source();
        const auto upper = texture_mapping_modulate_expolygon_perimeter_path_v2(upper_source, context,
            [&](const auto &) { return target; });
        REQUIRE_FALSE(upper.thin_recovery_material.empty());
        const auto upper_centers = offset_ex(upper.expolygons, -scale_(*context.printable_guard_distance_mm));
        REQUIRE(v2_contains(upper_centers, Point::new_scale(12., 5.)));
        const ExPolygon lower_source(Polygon(Points{Point::new_scale(0., 4.4), Point::new_scale(18., 4.4),
                                                    Point::new_scale(18., 14.4), Point::new_scale(0., 14.4)}));
        --context.layer_index;
        V2SampleTrace control_trace, supported_trace;
        const auto control = texture_mapping_modulate_expolygon_perimeter_path_v2(lower_source, context,
            [&](const auto &sample) { record_v2_sample(control_trace, sample); return target; });
        const auto control_centers = offset_ex(control.expolygons, -scale_(*context.printable_guard_distance_mm));
        CHECK_FALSE(v2_contains(control_centers, Point::new_scale(12., 5.)));
        context.inherited_thin_recovery = &upper.thin_recovery_material;
        const auto supported = texture_mapping_modulate_expolygon_perimeter_path_v2(lower_source, context,
            [&](const auto &sample) { record_v2_sample(supported_trace, sample); return target; });
        require_recovered_v2_geometry(lower_source, supported);
        const std::string supported_geometry = v2_material_summary(supported.expolygons);
        const std::string upper_increment_geometry = v2_material_summary(upper.thin_recovery_material);
        CAPTURE(supported_geometry, upper_increment_geometry);
        REQUIRE(supported.expolygons.size() == 1);
        CHECK(supported_trace == control_trace);
        const auto supported_centers = offset_ex(supported.expolygons, -scale_(*context.printable_guard_distance_mm));
        CHECK(v2_contains(supported_centers, Point::new_scale(12., 5.)));
        const ExPolygons neck_window {ExPolygon(Polygon(Points{Point::new_scale(11., 4.4), Point::new_scale(13., 4.4),
                                                               Point::new_scale(13., 5.6), Point::new_scale(11., 5.6)}))};
        const auto actual_upper_neck_centers = intersection_ex(upper_centers, neck_window);
        REQUIRE(area(actual_upper_neck_centers) > 0.);
        CHECK_FALSE(diff_ex(actual_upper_neck_centers, control_centers).empty());
        CHECK(diff_ex(actual_upper_neck_centers, supported_centers).empty());
        CHECK_FALSE(supported.expolygons.front().contains(Point::new_scale(.2, 11.), true));
        CHECK(supported.expolygons.front().area() < .98 * lower_source.area());
        // Relay only material actually added to this lower candidate, never
        // the broad upper support mask that its ordinary body already covers.
        const auto expected_material = diff_ex(supported.expolygons, control.expolygons);
        check_same_v2_material(supported.thin_recovery_material, expected_material);
        CHECK(intersection_ex(supported.thin_recovery_material, control.expolygons).empty());
        --context.layer_index;
        context.inherited_thin_recovery = &supported.thin_recovery_material;
        const auto next = texture_mapping_modulate_expolygon_perimeter_path_v2(lower_source, context,
            [&](const auto &) { return target; });
        require_recovered_v2_geometry(lower_source, next);
        check_same_v2_material(next.thin_recovery_material, supported.thin_recovery_material);
        check_same_v2_material(next.expolygons, supported.expolygons);
    }
    SECTION("Incoming support is clipped to the current source and its holes without being dilated") {
        const ExPolygon source = uniform_v2_closed_boundary(true);
        const ExPolygons inherited {ExPolygon(Polygon(Points{Point::new_scale(1.5, -.8), Point::new_scale(7., -.8),
                                                             Point::new_scale(7., .8), Point::new_scale(1.5, .8)}))};
        const auto control = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { return target; });
        REQUIRE(control.thin_recovery_material.empty());
        context.inherited_thin_recovery = &inherited;
        const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { return target; });
        require_recovered_v2_geometry(source, result);
        const auto expected = diff_ex(intersection_ex(inherited, ExPolygons{source}), control.expolygons);
        check_same_v2_material(result.thin_recovery_material, expected);
        CHECK_FALSE(v2_contains(result.thin_recovery_material, Point::new_scale(3., 0.)));
        CHECK(v2_contains(result.thin_recovery_material, Point::new_scale(5.9, 0.)));
        CHECK(v2_contains(result.thin_recovery_material, Point::new_scale(2.2, 0.)));
        CHECK_FALSE(v2_contains(result.thin_recovery_material, Point::new_scale(1.7, 0.)));
        CHECK_FALSE(v2_contains(result.thin_recovery_material, Point::new_scale(6.5, 0.)));
        CHECK_FALSE(v2_contains(result.thin_recovery_material, Point::new_scale(3., 1.)));
        REQUIRE(result.expolygons.size() == 1);
        REQUIRE(result.expolygons.front().holes.size() == 1);
        CHECK_FALSE(result.expolygons.front().contains(Point::new_scale(0., 0.), true));
        CHECK(result.expolygons.front().contains(Point::new_scale(5.9, 0.), true));
        CHECK_FALSE(result.expolygons.front().contains(Point::new_scale(-5.9, 0.), true));
        context.inherited_thin_recovery = &result.thin_recovery_material;
        --context.layer_index;
        const auto next = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { return target; });
        check_same_v2_material(next.thin_recovery_material, result.thin_recovery_material);
        check_same_v2_material(next.expolygons, result.expolygons);
    }
    SECTION("Incoming material already covered by a candidate stops propagating") {
        const ExPolygon source = uniform_v2_closed_boundary(true);
        const ExPolygons inherited {ExPolygon(Polygon(Points{Point::new_scale(3., -.2), Point::new_scale(4., -.2),
                                                             Point::new_scale(4., .2), Point::new_scale(3., .2)}))};
        const auto control = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { return target; });
        REQUIRE_FALSE(control.report.used_fallback());
        REQUIRE(control.thin_recovery_material.empty());
        REQUIRE(diff_ex(inherited, control.expolygons).empty());
        context.inherited_thin_recovery = &inherited;
        const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { return target; });
        require_recovered_v2_geometry(source, result);
        check_same_v2_material(result.expolygons, control.expolygons);
        CHECK(result.thin_recovery_material.empty());
        CHECK(result.report.recovered_surface_count == 0);
        context.inherited_thin_recovery = &result.thin_recovery_material;
        --context.layer_index;
        const auto lower = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { return target; });
        check_same_v2_material(lower.expolygons, control.expolygons);
        CHECK(lower.thin_recovery_material.empty());
    }
    SECTION("Inherited patches cannot rescue a candidate rejected by the area guard") {
        context.printable_guard_distance_mm.reset();
        const ExPolygon source(Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(1.73, 0.),
                                              Point::new_scale(1.73, 1.73), Point::new_scale(0., 1.73)}));
        const ExPolygons inherited {ExPolygon(Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(.4, 0.),
                                                             Point::new_scale(.4, 1.73), Point::new_scale(0., 1.73)}))};
        context.inherited_thin_recovery = &inherited;
        const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { return target; });
        // The requested .63 mm inset leaves only 7.38% area. Incoming support
        // must not change the candidate's original minimum-area acceptance.
        CHECK(result.report.outcome == TextureMappingGeometryOutcome::GeometryRejected);
        CHECK(result.report.fallback_surface_count == 1);
        CHECK(result.report.recovered_surface_count == 0);
        CHECK(result.expolygons == ExPolygons{source});
        CHECK(result.thin_recovery_material.empty());
    }
    SECTION("Sharp source joins recover locally without erasing distant modulation") {
        context.printable_guard_distance_mm.reset();
        const ExPolygon source(Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(10., 0.),
                                              Point::new_scale(0., 10.)}));
        const ExPolygons inherited {ExPolygon(Polygon(Points{Point::new_scale(8., -1.), Point::new_scale(11., -1.),
                                                             Point::new_scale(11., 2.), Point::new_scale(8., 2.)})),
                                   ExPolygon(Polygon(Points{Point::new_scale(-1., 8.), Point::new_scale(2., 8.),
                                                             Point::new_scale(2., 11.), Point::new_scale(-1., 11.)}))};
        const auto candidate = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { return target; });
        REQUIRE_FALSE(candidate.report.used_fallback());
        context.inherited_thin_recovery = &inherited;
        const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { return target; });
        require_recovered_v2_geometry(source, result);
        CHECK(result.report.outcome == TextureMappingGeometryOutcome::Modulated);
        CHECK(v2_contains(result.expolygons, Point::new_scale(10., 0.)));
        CHECK(v2_contains(result.expolygons, Point::new_scale(0., 10.)));
        CHECK_FALSE(v2_contains(result.expolygons, Point::new_scale(.2, .2)));
        CHECK(v2_contains(result.expolygons, Point::new_scale(1., 1.)));
        check_same_v2_material(result.thin_recovery_material, diff_ex(result.expolygons, candidate.expolygons));
    }
    SECTION("An area-error fallback stops incoming support already covered by its source") {
        context.printable_guard_distance_mm.reset();
        const ExPolygon source(Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(1.73, 0.),
                                              Point::new_scale(1.73, 1.73), Point::new_scale(0., 1.73)}));
        const ExPolygons inherited {ExPolygon(Polygon(Points{Point::new_scale(0., .4), Point::new_scale(.4, .4),
                                                             Point::new_scale(.4, 1.3), Point::new_scale(0., 1.3)}))};
        context.inherited_thin_recovery = &inherited;
        const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) { return target; });
        CHECK(result.report.outcome == TextureMappingGeometryOutcome::GeometryRejected);
        CHECK(result.report.fallback_surface_count == 1);
        CHECK(result.report.recovered_surface_count == 0);
        CHECK(result.expolygons == ExPolygons{source});
        CHECK(result.thin_recovery_material.empty());
    }
}
TEST_CASE("V2 preserves a printable acute appendage while consuming an ordinary short bevel",
          "[texture-mapping][perimeter-path-v2][v2-local-join-recovery]")
{
    const bool with_hole = GENERATE(false, true);
    CAPTURE(with_hole);
    // The printable 4 mm wide appendage has a finite 53-degree tip whose
    // miter exceeds 2. The ordinary 0.141 mm convex bevel must be consumed.
    ExPolygon source(Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(20., 0.),
        Point::new_scale(20., 4.), Point::new_scale(24., 6.), Point::new_scale(20., 8.),
        Point::new_scale(20., 11.9), Point::new_scale(19.9, 12.), Point::new_scale(0., 12.)}));
    if (with_hole)
        source.holes.emplace_back(Points{Point::new_scale(5., 4.), Point::new_scale(5., 8.),
                                       Point::new_scale(9., 8.), Point::new_scale(9., 4.)});
    REQUIRE(source.is_valid());
    auto context = thin_recovery_context();
    context.base_outer_width_mm = .95;
    context.sidewall_options.sampling_resolution_mm = .125f;
    context.sidewall_options.high_resolution_sampling = false;
    const auto target = TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);
    V2SampleTrace trace;
    std::vector<size_t> boundary_calls(with_hole ? 2 : 1, 0);
    const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const TextureMappingSurfaceSample &sample) {
            REQUIRE(sample.boundary_index < boundary_calls.size());
            CHECK(sample.sample_index == boundary_calls[sample.boundary_index]++);
            record_v2_sample(trace, sample);
            return target;
        });
    require_recovered_v2_geometry(source, result);
    REQUIRE(result.report.outcome == TextureMappingGeometryOutcome::Modulated);
    std::string component_geometry;
    for (const ExPolygon &part : result.expolygons) {
        const BoundingBox box = get_extents(part.contour);
        component_geometry += " area=" + std::to_string(part.area() * SCALING_FACTOR * SCALING_FACTOR) +
            " bbox=(" + std::to_string(unscale<double>(box.min.x())) + "," + std::to_string(unscale<double>(box.min.y())) +
            ")-(" + std::to_string(unscale<double>(box.max.x())) + "," + std::to_string(unscale<double>(box.max.y())) + ")";
        if (part.area() * SCALING_FACTOR * SCALING_FACTOR < 5.)
            for (const Point &point : part.contour.points)
                component_geometry += " (" + std::to_string(unscale<double>(point.x())) + "," +
                    std::to_string(unscale<double>(point.y())) + ")";
    }
    CAPTURE(component_geometry);
    const auto main_body = std::find_if(result.expolygons.begin(), result.expolygons.end(),
        [](const ExPolygon &part) { return part.contains(Point::new_scale(1., 6.), true); });
    REQUIRE(main_body != result.expolygons.end());
    const ExPolygon &mapped = *main_body;
    CHECK(mapped.holes.size() == source.holes.size());
    // This witness remains printable after both the requested .63 mm inset
    // and Classic's half-width offset; the original sharp tip need not remain.
    const auto expected_centers = offset_ex(ExPolygons{source},
        -scale_(.63 + *context.printable_guard_distance_mm), Slic3r::ClipperLib::jtMiter, DefaultMiterLimit);
    REQUIRE(v2_contains(expected_centers, Point::new_scale(20.5, 6.)));
    const auto printed_centers = offset_ex(result.expolygons, -scale_(*context.printable_guard_distance_mm));
    const auto connected = std::find_if(printed_centers.begin(), printed_centers.end(),
        [](const ExPolygon &part) { return part.contains(Point::new_scale(18., 6.), true) &&
                                          part.contains(Point::new_scale(20.5, 6.), true); });
    CHECK(connected != printed_centers.end());
    // The ordinary short bevel vanishes at .63 mm inset; keeping its old
    // corner would introduce an unrelated unmodulated patch.
    for (const Point &bevel : Points{Point::new_scale(20., 11.9), Point::new_scale(19.9, 12.)}) {
        const double distance_mm = std::sqrt(exact_ring_distance_squared(mapped.contour, bevel)) * SCALING_FACTOR;
        CAPTURE(bevel.x(), bevel.y(), distance_mm);
        CHECK(distance_mm == Approx(std::hypot(.63, .53)).margin(.007));
    }
    // Both local recoveries must leave the remote wall at its full target inset.
    for (const Point &probe : Points{Point::new_scale(0., 3.), Point::new_scale(0., 6.), Point::new_scale(0., 9.),
                                    Point::new_scale(4., 0.), Point::new_scale(10., 0.), Point::new_scale(16., 0.)}) {
        const double distance_mm = std::sqrt(exact_ring_distance_squared(mapped.contour, probe)) * SCALING_FACTOR;
        CAPTURE(probe.x(), probe.y(), distance_mm);
        CHECK(distance_mm == Approx(.63).margin(.007));
    }
    CHECK_FALSE(mapped.contains(Point::new_scale(.2, 6.), true));
    CHECK(mapped.contains(Point::new_scale(1., 6.), true));
    if (with_hole) {
        CHECK_FALSE(mapped.contains(Point::new_scale(7., 6.), true));
        CHECK_FALSE(mapped.contains(Point::new_scale(4.5, 6.), true));
    }
    const auto expected_samples = [](const Polygon &ring) {
        size_t count = 0;
        for (size_t i = 0; i < ring.points.size(); ++i)
            count += size_t(std::ceil((ring.points[(i + 1) % ring.points.size()] - ring.points[i]).cast<double>().norm() /
                                      scale_(.125)));
        return count;
    };
    CHECK(boundary_calls[0] == expected_samples(source.contour));
    if (with_hole)
        CHECK(boundary_calls[1] == expected_samples(source.holes.front()));
    CHECK(result.report.sampled_point_count == trace.size());
    std::sort(trace.begin(), trace.end());
    CHECK(std::adjacent_find(trace.begin(), trace.end()) == trace.end());
}

TEST_CASE("V2 consumes a short convex bevel at its ordinary uniform inset",
          "[texture-mapping][perimeter-path-v2][v2-local-join-recovery][v2-short-edge-consumption]")
{
    const bool with_hole = GENERATE(false, true);
    CAPTURE(with_hole);
    ExPolygon source(Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(20., 0.),
        Point::new_scale(20., 11.9), Point::new_scale(19.9, 12.), Point::new_scale(0., 12.)}));
    if (with_hole)
        source.holes.emplace_back(Points{Point::new_scale(5., 4.), Point::new_scale(5., 8.),
                                       Point::new_scale(9., 8.), Point::new_scale(9., 4.)});
    const auto expected = offset_ex(ExPolygons{source}, -scale_(.63), Slic3r::ClipperLib::jtMiter, DefaultMiterLimit);
    REQUIRE(expected.size() == 1);
    auto context = thin_recovery_context();
    context.sidewall_options.sampling_resolution_mm = .125f;
    context.sidewall_options.high_resolution_sampling = false;
    const auto target = TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);
    V2SampleTrace trace;
    const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const TextureMappingSurfaceSample &sample) { record_v2_sample(trace, sample); return target; });
    require_recovered_v2_geometry(source, result);
    REQUIRE(result.report.outcome == TextureMappingGeometryOutcome::Modulated);
    REQUIRE(result.expolygons.size() == 1);
    CHECK(result.thin_recovery_material.empty());
    const ExPolygon &mapped = result.expolygons.front();
    REQUIRE(mapped.holes.size() == source.holes.size());
    // Clipper's independent constant-distance offset removes the 0.141 mm
    // bevel. Compare both boundaries within the existing simplification budget.
    const auto check_boundary = [](const ExPolygon &actual, const ExPolygon &reference) {
        const auto check_ring = [&](const Polygon &ring) {
            for (const Point &point : ring.points) {
                double distance_squared = exact_ring_distance_squared(reference.contour, point);
                for (const Polygon &hole : reference.holes)
                    distance_squared = std::min(distance_squared, exact_ring_distance_squared(hole, point));
                const double distance_mm = std::sqrt(distance_squared) * SCALING_FACTOR;
                CAPTURE(point.x(), point.y(), distance_mm);
                CHECK(distance_mm <= .007);
            }
        };
        check_ring(actual.contour);
        for (const Polygon &hole : actual.holes) check_ring(hole);
    };
    check_boundary(mapped, expected.front());
    check_boundary(expected.front(), mapped);
    CHECK_FALSE(mapped.contains(Point::new_scale(19.7, 11.7), true));
    CHECK(mapped.contains(Point::new_scale(19.3, 11.3), true));
    size_t expected_calls = 0;
    const auto count_ring = [&](const Polygon &ring) {
        for (size_t i = 0; i < ring.points.size(); ++i)
            expected_calls += size_t(std::ceil((ring.points[(i + 1) % ring.points.size()] - ring.points[i]).cast<double>().norm() /
                                               scale_(.125)));
    };
    count_ring(source.contour);
    for (const Polygon &hole : source.holes) count_ring(hole);
    CHECK(trace.size() == expected_calls);
    CHECK(result.report.sampled_point_count == trace.size());
    std::sort(trace.begin(), trace.end());
    CHECK(std::adjacent_find(trace.begin(), trace.end()) == trace.end());
}

TEST_CASE("V2 keeps a finite zero-inset reversing corner local instead of rejecting the full contour",
          "[texture-mapping][perimeter-path-v2][v2-local-join-recovery][v2-zero-inset-reversal]")
{
    const bool with_hole = GENERATE(false, true);
    CAPTURE(with_hole);
    // Original integer points from GUI layer 382. The finite source corner
    // reverses almost 180 degrees, making 1 + normal_dot smaller than 1e-6.
    const Point a(-382165, 3177531), tip(-382780, 3178281), b(-374987, 3168769);
    const Vec2d incoming = (tip - a).cast<double>().normalized();
    const Vec2d outgoing = (b - tip).cast<double>().normalized();
    const double denominator = 1. + incoming.dot(outgoing);
    REQUIRE(std::isfinite(denominator));
    REQUIRE(denominator > 0.);
    REQUIRE(denominator <= 1e-6);
    ExPolygon source(Polygon(Points{Point(0, 2000000), Point(1000000, 2000000),
        Point(1000000, 4000000), Point(0, 4000000), a, tip, b}));
    if (with_hole)
        source.holes.emplace_back(Points{Point(200000, 2600000), Point(200000, 3000000),
                                       Point(600000, 3000000), Point(600000, 2600000)});
    REQUIRE(source.is_valid());
    auto context = clipped_boundary_context();
    context.base_outer_width_mm = .95;
    context.sidewall_options.sampling_resolution_mm = .125f;
    context.sidewall_options.high_resolution_sampling = false;
    const auto zero = TextureMappingRgbSampleResult::component_hit({{1.f, 0.f, 0.f, 0.f}}, 2);
    const auto shrink = TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);
    TextureMappingSurfaceSample query;
    query.local_point_scaled = tip;
    query.local_position_mm = tip.cast<double>() * SCALING_FACTOR;
    query.layer_index = context.layer_index;
    const auto inset = texture_mapping_surface_inset_mm(context, query, zero);
    REQUIRE(inset.has_value());
    REQUIRE(*inset == Approx(0.f).margin(1e-8f));

    SECTION("The zero-inset tip leaves complete color sampling and remote wall modulation intact") {
        V2SampleTrace trace;
        size_t tip_calls = 0;
        const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const TextureMappingSurfaceSample &sample) {
                record_v2_sample(trace, sample);
                if (sample.local_point_scaled == tip) { ++tip_calls; return zero; }
                return shrink;
            });
        require_recovered_v2_geometry(source, result);
        REQUIRE(result.report.outcome == TextureMappingGeometryOutcome::Modulated);
        CHECK(tip_calls == 1);
        CHECK(result.thin_recovery_material.empty());
        const auto body = std::find_if(result.expolygons.begin(), result.expolygons.end(),
            [](const ExPolygon &part) { return part.contains(Point(500000, 2400000), true); });
        REQUIRE(body != result.expolygons.end());
        CHECK(body->holes.size() == source.holes.size());
        for (const Point &probe : Points{Point(500000, 2000000), Point(1000000, 2600000), Point(1000000, 3400000)}) {
            const double distance_mm = std::sqrt(exact_ring_distance_squared(body->contour, probe)) * SCALING_FACTOR;
            CAPTURE(probe.x(), probe.y(), distance_mm);
            CHECK(distance_mm == Approx(.63).margin(.007));
        }
        size_t expected_calls = 0;
        const auto count_ring = [&](const Polygon &ring) {
            for (size_t i = 0; i < ring.points.size(); ++i)
                expected_calls += size_t(std::ceil((ring.points[(i + 1) % ring.points.size()] - ring.points[i]).cast<double>().norm() /
                                                   scale_(.125)));
        };
        count_ring(source.contour);
        for (const Polygon &hole : source.holes) count_ring(hole);
        CHECK(trace.size() == expected_calls);
        CHECK(result.report.sampled_point_count == trace.size());
        std::sort(trace.begin(), trace.end());
        CHECK(std::adjacent_find(trace.begin(), trace.end()) == trace.end());
    }
    SECTION("A source error at the finite reversing corner still aborts slicing") {
        size_t tip_calls = 0;
        const auto run = [&] { return texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const TextureMappingSurfaceSample &sample) {
                if (sample.local_point_scaled == tip) {
                    ++tip_calls;
                    return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::MissingRequiredSurface);
                }
                return shrink;
            }); };
        CHECK_THROWS_AS(run(), SlicingError);
        CHECK(tip_calls == 1);
    }
}

TEST_CASE("V2 wide rectangular walls do not create false thin recovery or isolated Classic corner loops",
          "[texture-mapping][perimeter-path-v2][thin-region-recovery][wide-corner-recovery]")
{
    const float visibility = GENERATE(0.f, .2f, .5f);
    CAPTURE(visibility);
    const ExPolygon source(Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(10., 0.),
                                         Point::new_scale(10., 10.), Point::new_scale(0., 10.)}));
    auto context = thin_recovery_context();
    const auto target = TextureMappingRgbSampleResult::component_hit({{visibility, 1.f - visibility, 0.f, 0.f}}, 2);
    V2SampleTrace control_trace, guarded_trace;
    context.printable_guard_distance_mm.reset();
    const auto control = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const auto &sample) { record_v2_sample(control_trace, sample); return target; });
    context.printable_guard_distance_mm = .5 * context.base_outer_width_mm + .0001;
    const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const auto &sample) { record_v2_sample(guarded_trace, sample); return target; });
    require_recovered_v2_geometry(source, result);
    CHECK(result.report.outcome == control.report.outcome);
    CHECK(control.report.outcome == (visibility < .5f ? TextureMappingGeometryOutcome::Modulated :
                                                     TextureMappingGeometryOutcome::Unchanged));
    CHECK(result.thin_recovery_material.empty());
    CHECK(result.report.recovered_surface_count == 0);
    CHECK(result.expolygons == control.expolygons);
    CHECK(guarded_trace == control_trace);
    const Flow flow = Flow::new_from_config_width(frExternalPerimeter,
        ConfigOptionFloatOrPercent(context.base_outer_width_mm, false), .4f, .2f);
    // Classic uses this actual flow half-width for its closed outer centers.
    const auto classic_centers = offset_ex(result.expolygons, -float(flow.scaled_width() / 2.));
    REQUIRE(classic_centers.size() == 1);
    CHECK(classic_centers.front().contains(Point::new_scale(5., 5.), true));
}

namespace {
ExPolygon v2_sampling_rectangle(double width_mm, double height_mm)
{
    return ExPolygon(Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(width_mm, 0.),
        Point::new_scale(width_mm, height_mm), Point::new_scale(0., height_mm)}));
}

TextureMappingRgbSampleResult v2_sampling_target()
{
    return TextureMappingRgbSampleResult::component_hit({{0.f, 1.f, 0.f, 0.f}}, 2);
}
}

TEST_CASE("V2 samples long straight walls without imposing a per-edge point limit",
          "[texture-mapping][perimeter-path-v2][v2-sampling-budget]")
{
    const double width_mm = GENERATE(300., 350., 700., 100.);
    CAPTURE(width_mm);
    const ExPolygon source = v2_sampling_rectangle(width_mm, 20.);
    auto context = clipped_boundary_context();
    context.base_outer_width_mm = .95;
    if (width_mm == 100.)
        context.sidewall_options.sampling_resolution_mm = .04f;
    const double maximum_step_mm = width_mm == 100. ? .02 : .08;
    size_t calls = 0, first_edge_calls = 0;
    double previous_distance = -1.;
    bool continuous_distance = true, sequential_indices = true;
    const auto result = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const TextureMappingSurfaceSample &sample) {
            sequential_indices &= sample.sample_index == calls;
            if (calls != 0) {
                const double step = sample.distance_along_boundary_mm - previous_distance;
                continuous_distance &= step > 0. && step <= maximum_step_mm + 1e-5;
            }
            previous_distance = sample.distance_along_boundary_mm;
            if (sample.local_point_scaled.y() == 0 && sample.inward_unit.y() > .5)
                ++first_edge_calls;
            ++calls;
            return v2_sampling_target();
        });
    REQUIRE(result.report.outcome == TextureMappingGeometryOutcome::Modulated);
    REQUIRE_FALSE(result.report.used_fallback());
    REQUIRE(result.expolygons.size() == 1);
    CHECK(result.report.sampled_point_count == calls);
    CHECK(sequential_indices);
    CHECK(continuous_distance);
    CHECK(previous_distance < 2. * (width_mm + 20.));
    if (width_mm != 300.)
        CHECK(first_edge_calls > 4096);
    const ExPolygon &mapped = result.expolygons.front();
    REQUIRE(mapped.is_valid());
    CHECK(mapped.contour.is_counter_clockwise());
    CHECK(mapped.holes.empty());
    CHECK(mapped.area() < source.area());
    CHECK(mapped.contains(Point::new_scale(width_mm / 2., 10.)));
    for (const Point &point : mapped.contour.points)
        CHECK(std::sqrt(exact_ring_distance_squared(source.contour, point)) * SCALING_FACTOR ==
              Approx(.63).margin(.007));
}

TEST_CASE("V2 keeps short-edge sampling positions and output when cancellation polling is installed",
          "[texture-mapping][perimeter-path-v2][v2-sampling-budget]")
{
    const ExPolygon source = v2_sampling_rectangle(8., 4.);
    auto context = clipped_boundary_context();
    context.base_outer_width_mm = .95;
    // An exactly representable pitch makes the reference points independent
    // of the default 0.16f resolution's floating-point rounding.
    context.sidewall_options.sampling_resolution_mm = .125f;
    context.sidewall_options.high_resolution_sampling = false;
    std::vector<TextureMappingSurfaceSample> samples;
    V2SampleTrace reference_trace, polled_trace;
    const auto reference = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const TextureMappingSurfaceSample &sample) {
            samples.push_back(sample);
            record_v2_sample(reference_trace, sample);
            return v2_sampling_target();
        });
    REQUIRE(reference.report.outcome == TextureMappingGeometryOutcome::Modulated);
    REQUIRE(samples.size() == 192);
    CHECK(samples[0].local_point_scaled == Point::new_scale(0., 0.));
    CHECK(samples[63].local_point_scaled == Point::new_scale(7.875, 0.));
    CHECK(samples[64].local_point_scaled == Point::new_scale(8., 0.));
    CHECK(samples[95].local_point_scaled == Point::new_scale(8., 3.875));
    CHECK(samples[96].local_point_scaled == Point::new_scale(8., 4.));
    CHECK((samples[159].local_point_scaled - Point::new_scale(.125, 4.)).squaredNorm() <= 1);
    CHECK(samples[160].local_point_scaled == Point::new_scale(0., 4.));
    CHECK((samples[191].local_point_scaled - Point::new_scale(0., .125)).squaredNorm() <= 1);
    for (size_t i = 0; i < samples.size(); ++i) {
        CHECK(samples[i].sample_index == i);
        CHECK(samples[i].distance_along_boundary_mm == Approx(double(i) * .125));
    }
    size_t cancellation_checks = 0;
    context.throw_if_canceled = [&] { ++cancellation_checks; };
    const auto polled = texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const TextureMappingSurfaceSample &sample) {
            record_v2_sample(polled_trace, sample);
            return v2_sampling_target();
        });
    CHECK(cancellation_checks > 0);
    CHECK(polled_trace == reference_trace);
    CHECK(polled.report.sampled_point_count == reference.report.sampled_point_count);
    CHECK(polled.report.outcome == reference.report.outcome);
    CHECK(polled.expolygons == reference.expolygons);
}

TEST_CASE("V2 rejects a single edge exceeding the total sampling budget before querying colors",
          "[texture-mapping][perimeter-path-v2][v2-sampling-budget]")
{
    // Stay within int32 scaled coordinates, while requesting over one million
    // samples at the minimum supported resolution with high resolution on.
    const ExPolygon source = v2_sampling_rectangle(20010., 25.);
    auto context = clipped_boundary_context();
    context.sidewall_options.sampling_resolution_mm = .04f;
    size_t calls = 0;
    const auto run = [&] {
        return texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
            [&](const auto &) {
                ++calls;
                // If admission regresses, stop immediately instead of sampling
                // the entire oversized edge during a failing test.
                return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::InvalidQuery);
            });
    };
    REQUIRE_THROWS_WITH(run(), Catch::Matchers::Contains("surface sampling resource limit was exceeded"));
    CHECK(calls == 0);
}

TEST_CASE("V2 counts protected samples from preceding edges against the remaining budget",
          "[texture-mapping][perimeter-path-v2][v2-sampling-budget]")
{
    // Start with a short downward edge. The next edge fits the full budget on
    // its own, but not the remaining budget; only about 1251 points are visited.
    const ExPolygon source(Polygon(Points{Point::new_scale(0., 25.), Point::new_scale(0., 0.),
        Point::new_scale(19980., 0.), Point::new_scale(19980., 25.)}));
    auto context = clipped_boundary_context();
    context.sidewall_options.sampling_resolution_mm = .04f;
    size_t protected_calls = 0, color_calls = 0;
    TextureMappingProtection protection;
    protection.predicate = [&](const TextureMappingSurfaceSample &sample) {
        ++protected_calls;
        // Stop immediately with a different error if the second edge was
        // incorrectly admitted, rather than generating a million test points.
        return sample.local_position_mm.y() > 0. ? TextureMappingProtectionDecision::Protect :
                                                  TextureMappingProtectionDecision::Invalid;
    };
    REQUIRE_THROWS_WITH(texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const auto &) { ++color_calls; return v2_sampling_target(); }, protection),
        Catch::Matchers::Contains("surface sampling resource limit was exceeded"));
    CHECK(protected_calls > 1200);
    CHECK(protected_calls < 1300);
    CHECK(color_calls == 0);
}

TEST_CASE("V2 observes cancellation while sampling a completely protected long wall",
          "[texture-mapping][perimeter-path-v2][v2-sampling-budget][cancellation]")
{
    const ExPolygon source = v2_sampling_rectangle(350., 20.);
    auto context = clipped_boundary_context();
    size_t protected_calls = 0, color_calls = 0;
    TextureMappingProtection protection;
    protection.predicate = [&](const auto &) {
        ++protected_calls;
        return TextureMappingProtectionDecision::Protect;
    };
    context.throw_if_canceled = [&] {
        if (protected_calls >= 256)
            throw CanceledException();
    };
    REQUIRE_THROWS_AS(texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const auto &) { ++color_calls; return v2_sampling_target(); }, protection), CanceledException);
    CHECK(protected_calls >= 256);
    CHECK(protected_calls < 4096);
    CHECK(color_calls == 0);
}

TEST_CASE("V2 propagates cancellation after boundary sampling without returning fallback geometry",
          "[texture-mapping][perimeter-path-v2][v2-sampling-budget][cancellation]")
{
    const ExPolygon source = v2_sampling_rectangle(16., 8.);
    auto context = clipped_boundary_context();
    context.sidewall_options.sampling_resolution_mm = .125f;
    context.sidewall_options.high_resolution_sampling = false;
    size_t calls = 0;
    context.throw_if_canceled = [&] {
        // All 384 boundary queries finish successfully before cancellation.
        if (calls == 384)
            throw CanceledException();
    };
    REQUIRE_THROWS_AS(texture_mapping_modulate_expolygon_perimeter_path_v2(source, context,
        [&](const auto &) { ++calls; return v2_sampling_target(); }), CanceledException);
    CHECK(calls == 384);
}
