#include <catch2/catch.hpp>

#include "libslic3r/ImageMapRawFilamentOffsetAtlas.hpp"
#include "libslic3r/ImageProjectionRawAtlas.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "slic3r/GUI/SurfaceTexturePreview.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <boost/filesystem.hpp>
#include <string>
#include <vector>

using namespace Slic3r;

TEST_CASE("Raw atlas projects onto both sides without changing filament values", "[texture_mapping][atlas]")
{
    ImageMapRawFilamentOffsetAtlas front;
    front.width = 2;
    front.height = 2;
    front.channels = 4;
    front.offsets = {64, 128, 192, 255, 64, 128, 192, 255,
                     64, 128, 192, 255, 64, 128, 192, 255};
    front.mask = {255, 255, 255, 255};
    front.filaments = {{1, "C", {}}, {2, "M", {}},
                       {3, "Y", {}}, {4, "W", {}}};
    front.metadata_json = R"({"filaments":[{"slot":1,"color":"C"}]})";
    ImageMapRawFilamentOffsetAtlas back = front;
    back.offsets = {255, 16, 32, 48, 255, 16, 32, 48,
                    255, 16, 32, 48, 255, 16, 32, 48};

    indexed_triangle_set mesh;
    mesh.vertices = {Vec3f(-0.5f, -0.5f, 0.f),
                     Vec3f(0.5f, -0.5f, 0.f),
                     Vec3f(0.f, 0.5f, 0.f)};
    mesh.indices = {Vec3i32(0, 1, 2), Vec3i32(0, 2, 1)};

    ImageProjectionParameters parameters;
    parameters.viewport_xywh = {0, 0, 100, 100};
    // All three triangle vertices are outside this small overlay, while the
    // overlay center is inside the triangle.
    parameters.overlay = {45., 45., 10., 10., 0.};
    const auto projected_front = project_raw_filament_offset_atlas_to_mesh(front, mesh, parameters);
    REQUIRE(projected_front.succeeded());
    REQUIRE(projected_front.projected_triangle_count == 1);
    CHECK(projected_front.atlas.triangle_uvs[0].valid == 1);
    CHECK(projected_front.atlas.triangle_uvs[1].valid == 0);

    parameters.camera_forward_world = Vec3d(0., 0., 1.);
    const auto projected_back = project_raw_filament_offset_atlas_to_mesh(back, mesh, parameters);
    REQUIRE(projected_back.succeeded());
    REQUIRE(projected_back.projected_triangle_count == 1);
    CHECK(projected_back.atlas.triangle_uvs[0].valid == 0);
    CHECK(projected_back.atlas.triangle_uvs[1].valid == 1);

    const auto merged = merge_raw_atlas_projections(projected_front.atlas, projected_back.atlas);
    REQUIRE(merged.has_value());
    CHECK(merged->width == 8);
    CHECK(merged->triangle_uvs[0].valid == 1);
    CHECK(merged->triangle_uvs[1].valid == 1);
    const auto front_sample = sample_projected_raw_atlas(*merged, mesh, 0, Vec3f(0.f, 0.f, 0.f));
    const auto back_sample = sample_projected_raw_atlas(*merged, mesh, 1, Vec3f(0.f, 0.f, 0.f));
    REQUIRE(front_sample.outcome == TextureMappingSampleOutcome::Hit);
    REQUIRE(back_sample.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(front_sample.raw_channels == 4);
    CHECK(front_sample.raw_weights[0] == Approx(64.f / 255.f));
    CHECK(front_sample.raw_weights[3] == Approx(1.f));
    CHECK(back_sample.raw_weights[0] == Approx(1.f));
    CHECK(back_sample.raw_weights[1] == Approx(16.f / 255.f));
    CHECK(sample_projected_raw_atlas(*merged, mesh, 0, Vec3f(0.49f, -0.49f, 0.f)).outcome ==
          TextureMappingSampleOutcome::Miss);

    TextureMappingOffsetContext context;
    context.mode = TextureMappingSidewallExecutionMode::LineWidth;
    context.component_colors = {{{0.f, 1.f, 1.f}}, {{1.f, 0.f, 1.f}},
                                {{1.f, 1.f, 0.f}}, {{1.f, 1.f, 1.f}}};
    TextureMappingSurfaceSample query;
    query.world_position_mm = Vec3d::Zero();
    const auto inset = texture_mapping_surface_inset_mm(context, query, front_sample);
    REQUIRE(inset.has_value());
    CHECK(*inset == Approx((context.maximum_outer_width_mm - context.minimum_outer_width_mm) *
                           context.global_strength * (1.f - 64.f / 255.f)));
    context.sidewall_options.component_strength_pct = {50.f, 100.f, 100.f, 100.f};
    const auto calibrated_inset = texture_mapping_surface_inset_mm(context, query, front_sample);
    REQUIRE(calibrated_inset.has_value());
    CHECK(*calibrated_inset == Approx((context.maximum_outer_width_mm - context.minimum_outer_width_mm) *
                                      context.global_strength * (1.f - 0.5f * 64.f / 255.f)));

    std::vector<uint8_t> persisted;
    REQUIRE(encode_projected_raw_atlas(*merged, persisted));
    RawAtlasInput reopened;
    REQUIRE(decode_projected_raw_atlas(persisted, reopened));
    CHECK(reopened == *merged);
    persisted.pop_back();
    CHECK_FALSE(decode_projected_raw_atlas(persisted, reopened));
}

TEST_CASE("ImageMap raw offset atlas preserves filament channels", "[texture_mapping][atlas]")
{
    ImageMapRawFilamentOffsetAtlas source;
    source.width = 2;
    source.height = 2;
    source.channels = 4;
    source.offsets = {170, 85, 255, 0,
                      0, 255, 0, 128,
                      255, 0, 0, 0,
                      17, 34, 51, 68};
    source.mask = {255, 0, 128, 255};
    source.filaments = {{1, "custom", "#0088b1"},
                        {2, "custom", "#9d4874"},
                        {3, "custom", "#b49f0b"},
                        {4, "custom", "#808383"}};

    std::vector<uint8_t> encoded;
    uint32_t encoded_width = 0, encoded_height = 0;
    std::string error;
    REQUIRE(encode_image_map_raw_filament_offset_atlas(
        source, encoded, encoded_width, encoded_height, &error));
    REQUIRE(image_map_raw_filament_offset_atlas_has_magic(
        encoded, encoded_width, encoded_height));
    std::vector<uint8_t> encoded_rgb;
    encoded_rgb.reserve(size_t(encoded_width) * encoded_height * 3);
    for (size_t pixel = 0; pixel < size_t(encoded_width) * encoded_height; ++pixel)
        encoded_rgb.insert(encoded_rgb.end(), encoded.begin() + pixel * 4,
                           encoded.begin() + pixel * 4 + 3);
    CHECK(image_map_raw_filament_offset_atlas_has_magic_rgb(
        encoded_rgb.data(), size_t(encoded_width) * encoded_height));

    ImageMapRawFilamentOffsetAtlas decoded;
    REQUIRE(decode_image_map_raw_filament_offset_atlas(
        encoded, encoded_width, encoded_height, decoded, &error));
    CHECK(decoded.width == source.width);
    CHECK(decoded.height == source.height);
    CHECK(decoded.channels == source.channels);
    CHECK(decoded.offsets == source.offsets);
    CHECK(decoded.mask == source.mask);
    REQUIRE(decoded.filaments.size() == 4);
    CHECK(decoded.filaments[3].slot == 4);
    CHECK(decoded.filaments[3].hex == "#808383");

    REQUIRE(image_map_raw_filament_offset_align_channels(decoded, {2, 1, 3, 4}));
    CHECK(decoded.offsets[0] == 85);
    CHECK(decoded.offsets[1] == 170);
    CHECK(decoded.filaments[0].slot == 2);
    CHECK(decoded.filaments[1].slot == 1);
    REQUIRE(image_map_raw_filament_offset_align_channels(decoded, {2, 1, 3, 4}));
    CHECK(decoded.offsets[0] == 85);
    CHECK(decoded.offsets[1] == 170);
    CHECK_FALSE(image_map_raw_filament_offset_align_channels(decoded, {1, 2, 3, 5}));

    encoded[0] = encoded[1] = encoded[2] = 255;
    CHECK_FALSE(image_map_raw_filament_offset_atlas_has_magic(
        encoded, encoded_width, encoded_height));
}

TEST_CASE("Raw atlas result-color preview uses all four filament controls", "[texture_mapping][atlas][preview]")
{
    RawAtlasInput raw;
    raw.width = 3;
    raw.height = 1;
    raw.channels = 4;
    // The two visible pixels have identical display RGB; only the fourth
    // filament control changes. The last pixel checks transparent coverage.
    raw.bytes = {255, 0, 0, 0, 255, 0, 0, 255, 255, 0, 0, 255};
    raw.mask = {255, 255, 0};
    raw.channel_semantics = {"C", "M", "Y", "W"};
    SurfaceTriangleUv uv;
    uv.valid = 1;
    uv.uv = {Vec2f(0.f, 0.f), Vec2f(1.f, 0.f), Vec2f(0.f, 1.f)};
    raw.triangle_uvs = {uv};
    REQUIRE(raw.valid());

    ImageTextureData source;
    source.image.width = raw.width;
    source.image.height = raw.height;
    source.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    source.image.pixels_rgba = {255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 0};
    source.triangle_uvs = raw.triangle_uvs;
    REQUIRE(source.valid());

    SurfaceColorPreviewSpecification specification;
    specification.ready = true;
    specification.simulate_result_colors = true;
    // Raw controls need material calibration but no RGB inverse-solver process widths.
    specification.simulation_parameters_valid = false;
    specification.component_colors = {{{0.f, 1.f, 1.f}}, {{1.f, 0.f, 1.f}},
                                      {{1.f, 1.f, 0.f}}, {{1.f, 1.f, 1.f}}};

    RgbaRaster predicted;
    REQUIRE(build_raw_atlas_preview_raster(raw, source, specification, predicted));
    CHECK(predicted.width == raw.width);
    CHECK(predicted.height == raw.height);
    REQUIRE(predicted.pixels_rgba.size() == source.image.pixels_rgba.size());
    const auto first_expected = generic_color_mix_predictor().predict(
        specification.component_colors, {1.f, 0.f, 0.f, 0.f},
        specification.solver_options.mix_model);
    const auto second_expected = generic_color_mix_predictor().predict(
        specification.component_colors, {1.f, 0.f, 0.f, 1.f},
        specification.solver_options.mix_model);
    for (size_t channel = 0; channel < 3; ++channel) {
        CHECK(float(predicted.pixels_rgba[channel]) / 255.f ==
              Approx(first_expected[channel]).margin(1.f / 255.f));
        CHECK(float(predicted.pixels_rgba[4 + channel]) / 255.f ==
              Approx(second_expected[channel]).margin(1.f / 255.f));
    }
    const std::array<uint8_t, 3> first_rgb = {
        predicted.pixels_rgba[0], predicted.pixels_rgba[1], predicted.pixels_rgba[2]};
    const std::array<uint8_t, 3> second_rgb = {
        predicted.pixels_rgba[4], predicted.pixels_rgba[5], predicted.pixels_rgba[6]};
    CHECK(first_rgb != second_rgb);
    CHECK(predicted.pixels_rgba[7] == 255);
    CHECK(predicted.pixels_rgba[11] == 0);

    specification.simulate_result_colors = false;
    RgbaRaster original;
    REQUIRE(build_raw_atlas_preview_raster(raw, source, specification, original));
    CHECK(original == source.image);

    specification.simulate_result_colors = true;
    specification.component_colors.pop_back();
    RgbaRaster unchanged = source.image;
    CHECK_FALSE(build_raw_atlas_preview_raster(raw, source, specification, unchanged));
    CHECK(unchanged == source.image);

    specification.component_colors.push_back({{1.f, 1.f, 1.f}});
    CHECK_FALSE(build_raw_atlas_preview_raster(raw, source, specification, unchanged,
                                               [] { return true; }));
    CHECK(unchanged == source.image);
}

TEST_CASE("Raw atlas survives a Creality 3MF save and reopen", "[texture_mapping][atlas][3mf]")
{
    Model model;
    ModelObject *object = model.add_object();
    object->name = "raw-atlas-box";
    ModelVolume *volume = object->add_volume(make_cube(20, 20, 4));
    object->add_instance();
    RawAtlasInput raw;
    raw.width = 2;
    raw.height = 2;
    raw.channels = 4;
    raw.bytes = {1, 2, 3, 4, 5, 6, 7, 8,
                 9, 10, 11, 12, 13, 14, 15, 16};
    raw.mask = {255, 0, 128, 255};
    raw.channel_semantics = {"C", "M", "Y", "W"};
    raw.metadata_json = R"({"calibration_sheet":{"sheet_uid":"1204"}})";
    raw.triangle_uvs.resize(volume->mesh().its.indices.size());
    raw.triangle_uvs.front().valid = 1;
    raw.triangle_uvs.front().uv = {Vec2f(0.f, 0.f), Vec2f(1.f, 0.f), Vec2f(0.f, 1.f)};
    REQUIRE(volume->surface_color_data.replace_raw_atlas(raw, volume->mesh().its));

    const boost::filesystem::path path = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("creality-raw-atlas-%%%%-%%%%.3mf");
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
    ConfigSubstitutionContext substitutions{ForwardCompatibilitySubstitutionRule::Disable};
    PlateDataPtrs plates;
    std::vector<Preset *> presets;
    bool is_bbl = false;
    Semver version;
    const bool loaded = load_bbs_3mf(filename.c_str(), &reopened_config, &substitutions,
                                     &reopened_model, &plates, &presets, &is_bbl, &version,
                                     nullptr, LoadStrategy::LoadModel | LoadStrategy::LoadConfig);
    boost::filesystem::remove(path);
    REQUIRE(loaded);
    REQUIRE(reopened_model.objects.size() == 1);
    REQUIRE(reopened_model.objects.front()->volumes.size() == 1);
    const RawAtlasInput *reopened = reopened_model.objects.front()->volumes.front()->surface_color_data.raw_atlas();
    REQUIRE(reopened != nullptr);
    CHECK(reopened->width == raw.width);
    CHECK(reopened->height == raw.height);
    CHECK(reopened->channels == raw.channels);
    CHECK(reopened->bytes == raw.bytes);
    CHECK(reopened->mask == raw.mask);
    CHECK(reopened->channel_semantics == raw.channel_semantics);
    CHECK(reopened->metadata_json == raw.metadata_json);
}

TEST_CASE("ImageMap raw offset atlas rejects malformed metadata without throwing", "[texture_mapping][atlas]")
{
    const std::string invalid_field = GENERATE("none", "json", "format", "image.width",
                                                "filaments.slot", "regions.offset_channels", "top_surface.encoding");
    INFO("Invalid metadata field: " << invalid_field);
    nlohmann::json metadata = nlohmann::json::parse(R"({
        "format":"raw_filament_offset_atlas",
        "image":{"width":1,"height":1,"channels":1},
        "filaments":[{"slot":1,"color":"C"}],
        "regions":[{"x":0,"y":1,"width":1,"height":1,"offset_channels":{"r":1}}]
    })");
    if (invalid_field == "format")
        metadata["format"] = 1;
    else if (invalid_field == "image.width")
        metadata["image"]["width"] = "one";
    else if (invalid_field == "filaments.slot")
        metadata["filaments"][0]["slot"] = "one";
    else if (invalid_field == "regions.offset_channels")
        metadata["regions"][0]["offset_channels"]["r"] = "one";
    else if (invalid_field == "top_surface.encoding")
        metadata["top_surface"] = {{"encoding", 1}};
    const std::string metadata_text = invalid_field == "json" ? "{" : metadata.dump();

    // Build a synthetic one-row metadata header followed by one payload row,
    // independently of the encoder and without downloaded calibration files.
    const char magic[] = "imagemap_raw_filament_offset";
    std::vector<uint8_t> header(magic, magic + sizeof(magic) - 1);
    header.push_back(1); // Version.
    header.push_back(1); // Metadata is present.
    const auto append_u32 = [&](uint32_t value) {
        for (int shift = 24; shift >= 0; shift -= 8)
            header.push_back(uint8_t((value >> shift) & 0xffu));
    };
    append_u32(1); // Header rows.
    append_u32(uint32_t(metadata_text.size()));
    header.insert(header.end(), metadata_text.begin(), metadata_text.end());
    const uint32_t atlas_width = uint32_t(header.size() * 8);
    constexpr uint32_t atlas_height = 2;
    std::vector<uint8_t> rgba(size_t(atlas_width) * atlas_height * 4, 255);
    for (size_t byte = 0; byte < header.size(); ++byte) {
        for (size_t bit = 0; bit < 8; ++bit) {
            const uint8_t value = (header[byte] & (uint8_t(1) << (7 - bit))) != 0 ? 255 : 0;
            const size_t pixel = (byte * 8 + bit) * 4;
            rgba[pixel] = rgba[pixel + 1] = rgba[pixel + 2] = value;
        }
    }
    rgba[size_t(atlas_width) * 4] = 77;

    ImageMapRawFilamentOffsetAtlas decoded;
    decoded.width = decoded.height = decoded.channels = 1;
    decoded.offsets = {42};
    decoded.mask = {255};
    decoded.metadata_json = "stale metadata";
    REQUIRE(decoded.valid());
    std::string error;
    bool succeeded = false;
    REQUIRE_NOTHROW(succeeded = decode_image_map_raw_filament_offset_atlas(
        rgba, atlas_width, atlas_height, decoded, &error));
    if (invalid_field == "none") {
        REQUIRE(succeeded);
        CHECK(decoded.valid());
        CHECK(decoded.offsets == std::vector<uint8_t>{77});
        CHECK(decoded.metadata_json == metadata_text);
        CHECK(error.empty());
    } else {
        CHECK_FALSE(succeeded);
        CHECK_FALSE(decoded.valid());
        CHECK(decoded.width == 0);
        CHECK(decoded.offsets.empty());
        CHECK(decoded.mask.empty());
        CHECK(decoded.metadata_json.empty());
        if (invalid_field == "json")
            CHECK(error == "ImageMap raw filament offset metadata is not valid JSON.");
        else
            CHECK(error.find("ImageMap raw filament offset metadata has invalid fields:") == 0);
    }
}
