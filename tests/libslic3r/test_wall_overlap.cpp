#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/PerimeterGenerator.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Preset.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>

using namespace Slic3r;

namespace {
struct WallSample {
    double y;
    double width;
    double volume_per_mm;
};

struct WallResult {
    std::vector<WallSample> samples;
    double fill_y = 0.;
};

WallResult generate_walls(bool arachne, double overlap, bool precise = false,
                          int wall_count = 3, bool hole = false, bool spiral = false)
{
    PrintRegionConfig region;
    PrintObjectConfig object;
    PrintConfig print;
    region.wall_loops.value = wall_count;
    region.wall_wall_overlap.value = overlap;
    region.precise_outer_wall.value = precise;
    region.wall_sequence.value = WallSequence::InnerOuter;
    region.only_one_wall_top.value = false;
    region.only_one_wall_first_layer.value = false;
    region.alternate_extra_wall.value = false;
    region.detect_thin_wall.value = false;
    region.detect_overhang_wall.value = false;
    region.infill_wall_overlap.value = 0.;
    region.top_bottom_infill_wall_overlap.value = 0.;

    ExPolygon polygon(Polygon({Point::new_scale(0., 0.), Point::new_scale(20., 0.),
                               Point::new_scale(20., 20.), Point::new_scale(0., 20.)}));
    if (hole) {
        Polygon inner({Point::new_scale(6., 6.), Point::new_scale(6., 14.),
                       Point::new_scale(14., 14.), Point::new_scale(14., 6.)});
        polygon.holes.push_back(std::move(inner));
    }
    SurfaceCollection slices;
    slices.surfaces.emplace_back(stInternal, polygon);
    LayerRegionPtrs compatible;
    ExtrusionEntityCollection loops, gaps;
    SurfaceCollection fills;
    ExPolygons fill_no_overlap;
    std::vector<LoopNode> nodes;
    const Flow inner_flow(0.45f, 0.2f, 0.4f);
    PerimeterGenerator generator(&slices, &compatible, 0.2, 0.3, inner_flow,
        &region, &object, &print, spiral, &loops, &gaps, &fills, &fill_no_overlap, &nodes);
    generator.layer_id = 1;
    generator.ext_perimeter_flow = Flow(0.42f, 0.2f, 0.4f);
    generator.solid_infill_flow = inner_flow;
    if (arachne)
        generator.process_arachne();
    else
        generator.process_classic();

    WallResult result;
    auto sample_path = [&result](const ExtrusionPath &path) {
        const Points &points = path.polyline.points;
        for (size_t i = 1; i < points.size(); ++i) {
            const Point &a = points[i - 1], &b = points[i];
            if (std::abs(double(a.y()) - b.y()) > SCALED_EPSILON || a.y() >= scaled<coord_t>(10.))
                continue;
            if (std::min(a.x(), b.x()) <= scaled<coord_t>(10.) &&
                std::max(a.x(), b.x()) > scaled<coord_t>(10.))
                result.samples.push_back({unscale<double>(a.y()), path.width, path.mm3_per_mm});
        }
    };
    std::function<void(const ExtrusionEntity &)> visit = [&](const ExtrusionEntity &entity) {
        if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
            for (const ExtrusionEntity *child : collection->entities)
                visit(*child);
        } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
            for (const ExtrusionPath &path : loop->paths)
                sample_path(path);
        } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
            for (const ExtrusionPath &path : multi->paths)
                sample_path(path);
        } else if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
            sample_path(*path);
        } else {
            FAIL("Unexpected wall entity");
        }
    };
    visit(loops);
    std::sort(result.samples.begin(), result.samples.end(), [](const WallSample &a, const WallSample &b) { return a.y < b.y; });
    if (!fills.empty())
        result.fill_y = unscale<double>(get_extents(fills.surfaces).min.y());
    return result;
}
} // namespace

TEST_CASE("Additional overlap packs all walls while preserving extrusion and outer boundaries", "[WallOverlap]")
{
    const bool arachne = GENERATE(false, true);
    const bool precise = GENERATE(false, true);
    const bool hole = GENERATE(false, true);
    CAPTURE(arachne, precise, hole);
    const WallResult original = generate_walls(arachne, 0., precise, 3, hole);
    const WallResult packed = generate_walls(arachne, 0.05, precise, 3, hole);
    REQUIRE(original.samples.size() == (hole ? 6 : 3));
    REQUIRE(packed.samples.size() == original.samples.size());
    for (size_t i = 0; i < original.samples.size(); ++i) {
        // The first three samples are the outer contour's walls; the next
        // three approach the hole from outside, in the reverse wall order.
        const double displacement = i < 3 ? -0.05 * i : 0.05 * (5 - i);
        CHECK(packed.samples[i].y == Approx(original.samples[i].y + displacement).margin(0.002));
        CHECK(packed.samples[i].width == Approx(original.samples[i].width).margin(0.002));
        CHECK(packed.samples[i].volume_per_mm == Approx(original.samples[i].volume_per_mm).margin(0.0005));
    }
    CHECK(packed.fill_y == Approx(original.fill_y - 0.10).margin(0.002));
}

TEST_CASE("Additional overlap leaves single walls and spiral mode unchanged", "[WallOverlap]")
{
    const bool arachne = GENERATE(false, true);
    const bool spiral = GENERATE(false, true);
    if (arachne && spiral)
        return; // Spiral mode uses the classic generator.
    const WallResult original = generate_walls(arachne, 0., false, 1, false, spiral);
    const WallResult packed = generate_walls(arachne, 0.05, false, 1, false, spiral);
    REQUIRE(original.samples.size() == 1);
    REQUIRE(packed.samples.size() == 1);
    CHECK(packed.samples.front().y == original.samples.front().y);
    CHECK(packed.samples.front().width == original.samples.front().width);
    CHECK(packed.samples.front().volume_per_mm == original.samples.front().volume_per_mm);
    CHECK(packed.fill_y == original.fill_y);
}

TEST_CASE("Wall overlap persists through config serialization and defaults to zero", "[WallOverlap]")
{
    PrintRegionConfig defaults;
    CHECK(defaults.wall_wall_overlap.value == 0.);
    DynamicPrintConfig source;
    source.set_key_value("wall_wall_overlap", new ConfigOptionFloat(0.05));
    DynamicPrintConfig restored;
    restored.set_deserialize_strict("wall_wall_overlap", source.opt_serialize("wall_wall_overlap"));
    CHECK(restored.opt_float("wall_wall_overlap") == Approx(0.05));
}

TEST_CASE("Print presets include wall overlap before the settings UI reads it", "[WallOverlap]")
{
    PresetCollection presets(Preset::TYPE_PRINT, Preset::print_options(),
                             static_cast<const PrintRegionConfig&>(FullPrintConfig::defaults()));
    const DynamicPrintConfig& defaults = presets.default_preset().config;
    REQUIRE(defaults.has("wall_wall_overlap"));
    CHECK(defaults.opt_float("wall_wall_overlap") == 0.);

    DynamicPrintConfig saved;
    saved.set_deserialize_strict("wall_wall_overlap", "0.05");
    DynamicPrintConfig restored = defaults;
    restored.apply_only(saved, Preset::print_options(), true);
    REQUIRE(restored.has("wall_wall_overlap"));
    CHECK(restored.opt_float("wall_wall_overlap") == Approx(0.05));
}

TEST_CASE("Wall overlap clamps unsafe input without collapsing the wall spacing", "[WallOverlap]")
{
    const bool arachne = GENERATE(false, true);
    const WallResult original = generate_walls(arachne, 0.);
    REQUIRE(original.samples.size() == 3);
    for (double invalid : {-1., std::numeric_limits<double>::quiet_NaN()}) {
        const WallResult unchanged = generate_walls(arachne, invalid);
        REQUIRE(unchanged.samples.size() == original.samples.size());
        for (size_t i = 0; i < original.samples.size(); ++i)
            CHECK(unchanged.samples[i].y == original.samples[i].y);
    }
    const WallResult limited = generate_walls(arachne, 100.);
    REQUIRE(limited.samples.size() == 3);
    const double limit = unscale<double>(Flow(0.42f, 0.2f, 0.4f).scaled_spacing() / 2);
    for (size_t i = 0; i < original.samples.size(); ++i) {
        CHECK(limited.samples[i].y == Approx(original.samples[i].y - i * limit).margin(0.002));
        CHECK(limited.samples[i].width == Approx(original.samples[i].width).margin(0.002));
        if (i > 0)
            CHECK(limited.samples[i].y > limited.samples[i - 1].y);
    }
}
