#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/FDM/FlushReceiver/Motion.hpp"
#include "libslic3r/FDM/FlushReceiver/Support.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/support_new/SupportCommon.hpp"

#include <algorithm>
#include <initializer_list>
#include <limits>
#include <memory>
#include <sstream>
#include <utility>

using namespace Slic3r;

namespace {
using Source = SupportFlushPathSource;

ExtrusionPath source_test_path(double x = 0.)
{
    ExtrusionPath path(erSupportMaterial, 0.08, 0.44f, 0.2f);
    path.polyline = Polyline(Points{Point::new_scale(x, 0.), Point::new_scale(x + 1., 0.)});
    return path;
}

void check_sources(const ExtrusionEntityCollection& collection, const std::vector<Source>& sources)
{
    REQUIRE(collection.size() == sources.size());
    for (size_t i = 0; i < sources.size(); ++i) {
        INFO("direct child " << i);
        CHECK(collection.support_flush_source(i) == sources[i]);
    }
}

Polygon support_rectangle(double x_min = 0., double x_max = 12.)
{
    return Polygon(Points{Point::new_scale(x_min, 0.), Point::new_scale(x_max, 0.),
                          Point::new_scale(x_max, 12.), Point::new_scale(x_min, 12.)});
}

// Exercise the active support toolpath generator with controlled real polygons,
// flows, print heights and source buckets. This avoids an overhang detector deciding
// whether the regression's critical contact/base overlap exists. A small genuinely
// sliced object supplies the production config and SupportParameters/Flow setup.
struct SupportToolpathFixture {
    Model model;
    Print print;
    PrintObject* object = nullptr;
    SupportLayerPtrs output;
    std::vector<std::unique_ptr<SupportGeneratorLayer>> storage;
    SupportGeneratorLayersPtr raft, bottom, top, base, interface, base_interface;

    using Settings = std::initializer_list<std::pair<const char*, const char*>>;
    SupportToolpathFixture(Settings overrides = Settings{})
    {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_num_filaments(1);
        config.set_deserialize_strict({{"filament_map", "1"}, {"filament_map_2", "0"}, {"filament_map_mode", "Manual"},{"layer_height", 0.2}, {"initial_layer_print_height", 0.2},
            {"enable_support", true}, {"support_type", "normal(auto)"},
            {"support_style", "grid"}, {"support_interface_top_layers", 2},
            {"support_interface_bottom_layers", 2}, {"tree_support_wall_count", 0},
            {"support_filament", 0}, {"support_interface_filament", 0},
            {"support_interface_loop_pattern", false}});
        for (const auto& setting : overrides)
            config.set_deserialize_strict(setting.first, setting.second);
        ModelObject* model_object = model.add_object();
        model_object->add_volume(make_cube(20., 20., 2.))->config.set_key_value("extruder", new ConfigOptionInt(1));
        model_object->add_instance();
        print.apply(model, config);
        print.set_status_silent();
        REQUIRE(print.objects().size() == 1);
        object = print.get_object(size_t(0));
        object->slice();
        REQUIRE(object->layer_count() > 0);
    }

    SupportGeneratorLayer& add(SupportGeneratorLayersPtr& bucket, SupporLayerType type,
                              double z = 1., double height = 0.2, double x_min = 0., double x_max = 12.)
    {
        auto layer = std::make_unique<SupportGeneratorLayer>();
        layer->layer_type = type;
        layer->print_z = z;
        layer->bottom_z = z - height;
        layer->height = height;
        layer->polygons = {support_rectangle(x_min, x_max)};
        bucket.push_back(layer.get());
        storage.emplace_back(std::move(layer));
        return *bucket.back();
    }

    void add_output(double z = 1., double height = 0.2)
    {
        const int index = int(output.size());
        output.push_back(object->add_support_layer(index, index, height, z));
    }

    void generate(const PrintObjectConfig& config, const SupportParameters& parameters,
                  const SlicingParameters& slicing)
    {
        generate_support_toolpaths(*object, output, config, parameters, slicing,
                                   raft, bottom, top, base, interface, base_interface);
        for (const SupportLayer* layer : output) {
            REQUIRE_FALSE(layer->support_fills.empty());
            CHECK(layer->support_fills.total_volume() > 0.);
        }
    }

    void generate()
    {
        SupportParameters parameters(*object);
        generate(object->config(), parameters, object->slicing_parameters());
    }
};

bool contains_height(const ExtrusionEntity& entity, float height)
{
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity))
        return path->height == Approx(height).margin(1e-6);
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity))
        return std::any_of(multi->paths.begin(), multi->paths.end(), [height](const ExtrusionPath& path) {
            return path.height == Approx(height).margin(1e-6);
        });
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity))
        return std::any_of(collection->entities.begin(), collection->entities.end(), [height](const ExtrusionEntity* child) {
            return contains_height(*child, height);
        });
    return false;
}
} // namespace

TEST_CASE("Changing floor spacing preserves the roof on a shared support layer", "[SupportToolpaths]")
{
    auto lengths = [](const char* spacing) {
        SupportToolpathFixture fixture{{"support_interface_spacing", "0.5"}, {"support_bottom_interface_spacing", spacing}};
        fixture.add(fixture.top, sltTopContact, 1., 0.2, 0., 12.);
        fixture.add(fixture.bottom, sltBottomContact, 1., 0.2, 20., 32.);
        fixture.add_output();
        fixture.generate();
        Polylines paths;
        fixture.output.front()->support_fills.collect_polylines(paths);
        std::pair<double, double> result{};
        for (const Polyline& line : paths) {
            REQUIRE_FALSE(line.points.empty());
            (line.points.front().x() < scale_(16.) ? result.first : result.second) += line.length();
        }
        return result;
    };
    const auto wide = lengths("0.5");
    const auto dense = lengths("0.3");
    REQUIRE(wide.first > 0.);
    REQUIRE(wide.second > 0.);
    CHECK(dense.first == Approx(wide.first));
    CHECK(dense.second > wide.second);
}

TEST_CASE("Filled normal support emits the requested number of wall loops", "[SupportToolpaths]")
{
    for (int walls : {1, 2}) {
        SupportToolpathFixture fixture{{"tree_support_wall_count", walls == 1 ? "1" : "2"}, {"support_base_pattern", "rectilinear"}};
        fixture.add(fixture.base, sltBase);
        fixture.add_output();
        fixture.generate();
        Polylines lines;
        fixture.output.front()->support_fills.collect_polylines(lines);
        // The 12 mm square walls return to within one clipped seam of the start.
        const auto count = std::count_if(lines.begin(), lines.end(), [](const Polyline& line) {
            return line.points.size() >= 4 && line.length() > scale_(35.) &&
                   (line.points.front() - line.points.back()).cast<double>().norm() < scale_(0.5);
        });
        CHECK(count == walls);
    }
}

TEST_CASE("Support provenance survives owning collection copies and moves", "[SupportFlushSource]")
{
    ExtrusionEntityCollection original;
    original.texture_mapping_extruder_override = 1;
    original.append(source_test_path(), Source::BodyInfill);
    original.append(source_test_path(3.), Source::TopContact);
    original.append(source_test_path(6.));
    const std::vector<Source> expected{Source::BodyInfill, Source::TopContact, Source::Unknown};
    check_sources(original, expected);
    CHECK(original.has_support_flush_source(Source::BodyInfill));
    CHECK(original.has_support_flush_source(Source::Unknown));

    ExtrusionEntityCollection copied(original);
    check_sources(copied, expected);
    CHECK(copied.texture_mapping_extruder_override == 1);
    CHECK(copied.entities.front() != original.entities.front());
    CHECK(copied.total_volume() == Approx(original.total_volume()));
    ExtrusionEntityCollection assigned;
    assigned.append(source_test_path(20.), Source::Raft);
    assigned = original;
    assigned = assigned;
    check_sources(assigned, expected);
    CHECK(assigned.texture_mapping_extruder_override == 1);

    ExtrusionEntityCollection moved(std::move(copied));
    check_sources(moved, expected);
    CHECK(moved.texture_mapping_extruder_override == 1);
    ExtrusionEntityCollection move_assigned;
    move_assigned.append(source_test_path(30.), Source::Raft);
    move_assigned = std::move(assigned);
    check_sources(move_assigned, expected);
    CHECK(move_assigned.texture_mapping_extruder_override == 1);
    CHECK(move_assigned.total_volume() == Approx(original.total_volume()));
    std::unique_ptr<ExtrusionEntity> clone(original.clone());
    check_sources(*dynamic_cast<const ExtrusionEntityCollection*>(clone.get()), expected);
    CHECK(dynamic_cast<const ExtrusionEntityCollection*>(clone.get())->texture_mapping_extruder_override == 1);
}

TEST_CASE("Support provenance tracks mutations and rejects unproven replacements", "[SupportFlushSource]")
{
    ExtrusionEntityCollection collection;
    collection.append(source_test_path(), Source::BodyInfill);
    collection.append(source_test_path(3.), Source::BottomContact);
    collection.reverse();
    check_sources(collection, {Source::BottomContact, Source::BodyInfill});
    collection.remove(0);
    check_sources(collection, {Source::BodyInfill});
    collection.replace(0, source_test_path(9.));
    check_sources(collection, {Source::Unknown});

    ExtrusionEntityCollection other;
    other.append(source_test_path(12.), Source::Raft);
    collection.texture_mapping_extruder_override = 0;
    other.texture_mapping_extruder_override = 1;
    collection.swap(other);
    CHECK(collection.texture_mapping_extruder_override == 1);
    CHECK(other.texture_mapping_extruder_override == 0);
    check_sources(collection, {Source::Raft});
    check_sources(other, {Source::Unknown});
    collection.clear();
    CHECK(collection.texture_mapping_extruder_override == -1);
    collection.append(source_test_path());
    check_sources(collection, {Source::Unknown});
    CHECK_FALSE(collection.has_support_flush_source(Source::BodyInfill));
}

TEST_CASE("Appending raw paths cannot inherit the preceding support source", "[SupportFlushSource]")
{
    ExtrusionEntityCollection collection;
    collection.append(source_test_path(), Source::BodyInfill);
    ExtrusionEntitiesPtr batch{source_test_path(3.).clone(), source_test_path(6.).clone()};
    collection.append(std::move(batch), {Source::BaseInterface, Source::TopContact});
    check_sources(collection, {Source::BodyInfill, Source::BaseInterface, Source::TopContact});
    ExtrusionEntitiesPtr incomplete{source_test_path(9.).clone(), source_test_path(12.).clone()};
    collection.append(std::move(incomplete), {Source::BodyInfill});
    check_sources(collection, {Source::BodyInfill, Source::BaseInterface, Source::TopContact,
                               Source::Unknown, Source::Unknown});
    const ExtrusionPaths copied_paths{source_test_path(15.)};
    collection.append(copied_paths);
    collection.append(ExtrusionPaths{source_test_path(18.)});
    CHECK(collection.support_flush_source(5) == Source::Unknown);
    CHECK(collection.support_flush_source(6) == Source::Unknown);

    // An untracked direct-vector edit invalidates the sidecar instead of exposing
    // stale BodyInfill ownership. Production collectors keep this vector read-only.
    collection.entities.push_back(source_test_path(21.).clone());
    CHECK(collection.support_flush_source(0) == Source::Unknown);
    CHECK_FALSE(collection.has_support_flush_source(Source::BodyInfill));
}

TEST_CASE("Flatten and chaining preserve source boundaries", "[SupportFlushSource]")
{
    ExtrusionEntityCollection child;
    child.append(source_test_path(), Source::BodyInfill);
    child.append(source_test_path(10.), Source::TopContact);
    ExtrusionEntityCollection root;
    root.append(child);
    root.append(source_test_path(20.), Source::Raft);
    const auto flattened = root.flatten();
    check_sources(flattened, {Source::BodyInfill, Source::TopContact, Source::Raft});
    CHECK(flattened.total_volume() == Approx(root.total_volume()));
    const auto chained = child.chained_path_from(Point::new_scale(11., 0.));
    check_sources(chained, {Source::TopContact, Source::BodyInfill});

    root.set_support_flush_source(0, 1, Source::Mixed);
    const auto protected_flattened = root.flatten();
    check_sources(protected_flattened, {Source::Mixed, Source::Mixed, Source::Raft});
    child.no_sort = true;
    ExtrusionEntityCollection ordered;
    ordered.append(child, Source::Mixed);
    const auto retained = ordered.flatten(true);
    REQUIRE(retained.size() == 1);
    CHECK(retained.entities.front()->is_collection());
    CHECK(retained.support_flush_source(0) == Source::Mixed);
}

TEST_CASE("Only a pure ordinary Base without sheath receives BodyInfill provenance", "[SupportFlushSource][SupportToolpaths]")
{
    SupportToolpathFixture fixture;
    fixture.add_output();
    auto& base = fixture.add(fixture.base, sltBase);
    Source expected = Source::BodyInfill;
    SupportParameters parameters(*fixture.object);
    PrintObjectConfig config = fixture.object->config();
    SlicingParameters slicing = fixture.object->slicing_parameters();

    SECTION("ordinary body") {}
    SECTION("unknown generator layer") { base.layer_type = sltUnknown; expected = Source::Unknown; }
    SECTION("earlier mixed geometric union") { base.flush_source_mixed = true; expected = Source::Mixed; }
    SECTION("sheath and its associated infill remain protected") { parameters.with_sheath = true; expected = Source::BodyShell; }
    SECTION("first bed flange") {
        base.print_z = fixture.output.front()->print_z = 0.2;
        base.bottom_z = 0.;
        expected = Source::FirstLayerFlange;
    }
    SECTION("tree body through shared generator") { config.support_type.value = stTreeAuto; expected = Source::TreeBranch; }
    SECTION("organic contour") {
        config.support_type.value = stTreeAuto;
        parameters.support_style = smsTreeOrganic;
        config.tree_support_organic_validate_repair.value = false;
        expected = Source::OrganicContour;
    }
    fixture.generate(config, parameters, slicing);
    const auto& fills = fixture.output.front()->support_fills;
    for (size_t i = 0; i < fills.size(); ++i)
        CHECK(fills.support_flush_source(i) == expected);
    CHECK(fills.has_support_flush_source(Source::BodyInfill) == (expected == Source::BodyInfill));

    // Simplification runs after the support generator in the real pipeline.
    const size_t count = fills.size();
    fixture.output.front()->simplify_support_extrusion_path();
    REQUIRE(fills.size() == count);
    for (size_t i = 0; i < fills.size(); ++i)
        CHECK(fills.support_flush_source(i) == expected);
}

TEST_CASE("Disabled interfaces cannot disguise contact polygons as body", "[SupportFlushSource][SupportToolpaths]")
{
    SupportToolpathFixture fixture;
    fixture.add_output();
    Source expected = Source::Mixed;
    bool can_merge = true;
    SECTION("top contact unioned into base") {
        fixture.add(fixture.base, sltBase, 1., 0.2, 0., 6.);
        fixture.add(fixture.top, sltTopContact, 1., 0.2, 6., 12.);
    }
    SECTION("bottom contact unioned into base") {
        fixture.add(fixture.base, sltBase, 1., 0.2, 0., 6.);
        fixture.add(fixture.bottom, sltBottomContact, 1., 0.2, 6., 12.);
    }
    SECTION("top contact moved into an empty base bucket") {
        fixture.add(fixture.top, sltTopContact);
        expected = Source::TopContact;
    }
    SECTION("bottom contact moved into an empty base bucket") {
        fixture.add(fixture.bottom, sltBottomContact);
        expected = Source::BottomContact;
    }
    SECTION("unmerged interface-as-base remains protected") {
        fixture.add(fixture.top, sltTopContact);
        can_merge = false;
        expected = Source::InterfaceAsBase;
    }
    PrintObjectConfig config = fixture.object->config();
    config.support_interface_top_layers.value = 0;
    config.support_interface_bottom_layers.value = 0;
    SupportParameters parameters(*fixture.object);
    parameters.can_merge_support_regions = can_merge;
    fixture.generate(config, parameters, fixture.object->slicing_parameters());
    const auto& fills = fixture.output.front()->support_fills;
    CHECK_FALSE(fills.has_support_flush_source(Source::BodyInfill));
    for (size_t i = 0; i < fills.size(); ++i) {
        CHECK(fills.entities[i]->role() == erSupportMaterial);
        CHECK(fills.support_flush_source(i) == expected);
    }
}

TEST_CASE("Base-interface retains protection and transition role alongside body paths", "[SupportFlushSource][SupportToolpaths]")
{
    SupportToolpathFixture fixture;
    fixture.add_output();
    fixture.add(fixture.base, sltBase, 1., 0.2, 0., 6.);
    fixture.add(fixture.base_interface, sltTopInterface, 1., 0.2, 6., 12.);
    fixture.generate();
    const auto& fills = fixture.output.front()->support_fills;
    CHECK(fills.has_support_flush_source(Source::BodyInfill));
    CHECK(fills.has_support_flush_source(Source::BaseInterface));
    for (std::size_t i = 0; i < fills.size(); ++i)
        CHECK(fills.entities[i]->role() == (fills.support_flush_source(i) == Source::BaseInterface ?
            erSupportTransition : erSupportMaterial));
}

TEST_CASE("Overlap modulation preserves pure body and rejects mixed-source batches", "[SupportFlushSource][SupportToolpaths]")
{
    SupportToolpathFixture fixture;
    fixture.add_output(0.9, 0.1);
    fixture.add_output(1., 0.2);
    fixture.add(fixture.top, sltTopContact, 0.9, 0.1);
    bool mixed = false;
    SECTION("pure body remains identifiable after real height reduction") { fixture.add(fixture.base, sltBase); }
    SECTION("body and base-interface fragments cannot exchange provenance") {
        mixed = true;
        fixture.add(fixture.base, sltBase, 1., 0.2, 0., 6.);
        fixture.add(fixture.base_interface, sltTopInterface, 1., 0.2, 6., 12.);
    }
    fixture.generate();
    const auto& fills = fixture.output.back()->support_fills;
    CHECK(fills.has_support_flush_source(Source::BodyInfill) == !mixed);
    CHECK(fills.has_support_flush_source(Source::Mixed) == mixed);
    CHECK(std::any_of(fills.entities.begin(), fills.entities.end(), [](const ExtrusionEntity* entity) {
        return contains_height(*entity, 0.1f);
    }));
}

TEST_CASE("Raft remains non-receiving despite its support-material execution role", "[SupportFlushSource][SupportToolpaths]")
{
    SupportToolpathFixture fixture;
    fixture.add_output(0.2, 0.2);
    fixture.add(fixture.raft, sltRaftBase, 0.2, 0.2);
    SupportParameters parameters(*fixture.object);
    SlicingParameters slicing = fixture.object->slicing_parameters();
    slicing.base_raft_layers = 1;
    slicing.interface_raft_layers = 1;
    fixture.generate(fixture.object->config(), parameters, slicing);
    const auto& fills = fixture.output.front()->support_fills;
    CHECK_FALSE(fills.has_support_flush_source(Source::BodyInfill));
    for (size_t i = 0; i < fills.size(); ++i) {
        CHECK(fills.support_flush_source(i) == Source::Raft);
        CHECK(fills.entities[i]->role() == erSupportMaterial);
    }
}


TEST_CASE("Appending ironing preserves earlier body provenance", "[SupportFlushSource][SupportToolpaths]")
{
    SupportToolpathFixture fixture;
    fixture.add_output();
    fixture.add(fixture.base, sltBase, 1., 0.2, 0., 6.);
    fixture.add(fixture.top, sltTopContact, 1., 0.2, 6., 12.);
    SupportParameters parameters(*fixture.object);
    parameters.ironing = true;
    fixture.generate(fixture.object->config(), parameters, fixture.object->slicing_parameters());
    const auto& fills = fixture.output.front()->support_fills;
    CHECK(fills.has_support_flush_source(Source::BodyInfill));
    CHECK(fills.has_support_flush_source(Source::Ironing));
    CHECK(fills.entities.back()->role() == erIroning);
}

TEST_CASE("Source metadata does not change support geometry or entity ordering", "[SupportFlushSource][SupportToolpaths]")
{
    SupportToolpathFixture known;
    known.add_output();
    known.add(known.base, sltBase);
    known.generate();
    SupportToolpathFixture unknown;
    unknown.add_output();
    unknown.add(unknown.base, sltUnknown);
    unknown.generate();
    const auto& left = known.output.front()->support_fills;
    const auto& right = unknown.output.front()->support_fills;
    REQUIRE(left.size() == right.size());
    CHECK(left.total_volume() == Approx(right.total_volume()).epsilon(1e-12));
    REQUIRE(left.has_support_flush_source(Source::BodyInfill));
    CHECK_FALSE(right.has_support_flush_source(Source::BodyInfill));
    for (size_t i = 0; i < left.size(); ++i) {
        CHECK(left.entities[i]->role() == right.entities[i]->role());
        Polylines left_lines, right_lines;
        left.entities[i]->collect_polylines(left_lines);
        right.entities[i]->collect_polylines(right_lines);
        REQUIRE(left_lines.size() == right_lines.size());
        for (size_t j = 0; j < left_lines.size(); ++j)
            CHECK(left_lines[j].points == right_lines[j].points);
    }
}

namespace {
using Foundation = FlushReceiver::FoundationResult;

ExtrusionPath foundation_test_path(float height = 0.2f, double x_start = 1., double x_end = 11.,
                                   ExtrusionRole role = erSupportMaterial)
{
    const Flow flow(0.44f, height, 0.4f);
    ExtrusionPath path(role, flow.mm3_per_mm(), flow.width(), flow.height());
    path.polyline = Polyline(Points{Point::new_scale(x_start, 6.), Point::new_scale(x_end, 6.)});
    return path;
}

void install_nominal_foundation(SupportLayer& layer, double x_min = 0., double x_max = 12.,
                                ExtrusionRole role = erSupportMaterial)
{
    layer.support_islands = {ExPolygon(support_rectangle(x_min, x_max))};
    layer.support_fills.append(foundation_test_path(0.2f, x_min + 1., x_max - 1., role),
                               role == erSupportMaterial ? Source::BodyInfill : Source::TopContact);
}

double foundation_reference_spacing()
{
    return Flow(0.44f, 0.2f, 0.4f).spacing();
}
} // namespace

TEST_CASE("Real aligned body toolpaths have nominal foundations beyond the bed flange",
          "[SupportFlushSource][SupportToolpaths][SupportReceiverFoundation]")
{
    SupportToolpathFixture fixture;
    for (double z : {0.4, 0.6, 0.8}) {
        fixture.add_output(z, 0.2);
        fixture.add(fixture.base, sltBase, z, 0.2);
    }
    fixture.generate();
    const SupportParameters parameters(*fixture.object);
    const double reference_spacing = parameters.support_material_flow.spacing();
    size_t supported_after_old_rejection = 0;
    size_t supported_after_raw_radius_rejection = 0;

    // Both foundations are ordinary body layers with the same nominal boundary,
    // not an enlarged first-bed flange. The old width/island comparison rejects
    // their normal lateral footprints even though the support generator deliberately places
    // these centerlines half a nominal spacing inside its support region.
    for (size_t layer_index = 1; layer_index < fixture.output.size(); ++layer_index) {
        const SupportLayer& current = *fixture.output[layer_index];
        const SupportLayer& lower = *fixture.output[layer_index - 1];
        const double original_volume = current.support_fills.total_volume();
        for (size_t index = 0; index < current.support_fills.size(); ++index) {
            const ExtrusionEntity& entity = *current.support_fills.entities[index];
            REQUIRE(current.support_fills.support_flush_source(index) == Source::BodyInfill);
            const Foundation result = FlushReceiver::evaluate_support_foundation(
                entity, current, *fixture.object, reference_spacing);
            const Polylines centerlines = entity.as_polylines();
            const Polygons nominal = offset(centerlines, float(scale_(reference_spacing * 0.5)));
            const Polygons outside = diff(nominal, lower.support_islands);
            std::ostringstream geometry;
            geometry.precision(17);
            geometry << "layer=" << layer_index << " entity=" << index
                     << " reference_spacing=" << reference_spacing
                     << " raw_radius=" << float(scale_(reference_spacing * 0.5))
                     << " nominal_radius=" << coord_t(float(scale_(reference_spacing * 0.5)))
                     << " outside_polygons=" << outside.size();
            for (const Polygon& polygon : outside) {
                geometry << " outside_area_scaled=" << polygon.area() << " outside_points=";
                for (size_t point = 0; point < std::min(size_t(12), polygon.points.size()); ++point)
                    geometry << '(' << polygon.points[point].x() << ',' << polygon.points[point].y() << ')';
            }
            for (const Polyline& line : centerlines) {
                geometry << " centerline_points=";
                for (size_t point = 0; point < std::min(size_t(20), line.points.size()); ++point)
                    geometry << '(' << line.points[point].x() << ',' << line.points[point].y() << ')';
            }
            INFO(geometry.str());
            CHECK(result == Foundation::Supported);
            if (result == Foundation::Supported && !outside.empty())
                ++supported_after_raw_radius_rejection;
            if (result == Foundation::Supported &&
                !diff(entity.polygons_covered_by_width(), lower.support_islands).empty())
                ++supported_after_old_rejection;
        }
        CHECK(current.support_fills.total_volume() == original_volume);
    }
    REQUIRE(supported_after_old_rejection > 0);
    REQUIRE(supported_after_raw_radius_rejection > 0);
}

TEST_CASE("Every body leaf uses its real bottom height across unrelated support Z events",
          "[SupportFlushSource][SupportReceiverFoundation]")
{
    SupportToolpathFixture fixture;
    fixture.add_output(0.4, 0.2);
    fixture.add_output(0.5, 0.1);
    fixture.add_output(0.6, 0.1); // Aggregated minimum, not the tall body's height.
    install_nominal_foundation(*fixture.output[0]);
    install_nominal_foundation(*fixture.output[1], 20., 32., erSupportMaterialInterface);
    const ExtrusionPath tall_body = foundation_test_path(0.2f);
    const SupportLayer& current = *fixture.output.back();

    SECTION("a taller body skips an unrelated intervening contact layer") {
        CHECK(FlushReceiver::evaluate_support_foundation(
            tall_body, current, *fixture.object, foundation_reference_spacing()) == Foundation::Supported);
    }
    SECTION("ordered multipath leaves may have different real bottom heights") {
        ExtrusionMultiPath multipath;
        multipath.paths = {tall_body, foundation_test_path(0.1f, 21., 31.)};
        ExtrusionEntityCollection ordered;
        ordered.no_sort = true;
        ordered.append(multipath, Source::BodyInfill);
        const ExtrusionEntity* original_entity = ordered.entities.front();
        const double original_volume = ordered.total_volume();
        CHECK(FlushReceiver::evaluate_support_foundation(
            ordered, current, *fixture.object, foundation_reference_spacing()) == Foundation::Supported);
        CHECK(ordered.no_sort);
        CHECK(ordered.support_flush_source(0) == Source::BodyInfill);
        CHECK(ordered.entities.front() == original_entity);
        CHECK(ordered.total_volume() == original_volume);
    }
    SECTION("one leaf without its own foundation rejects the complete group") {
        ExtrusionMultiPath multipath;
        multipath.paths = {tall_body, foundation_test_path(0.1f)};
        CHECK(FlushReceiver::evaluate_support_foundation(
            multipath, current, *fixture.object, foundation_reference_spacing()) == Foundation::OutsideRegion);
    }
}

TEST_CASE("Missing support layers and genuinely unsupported nominal regions stay excluded",
          "[SupportFlushSource][SupportReceiverFoundation]")
{
    SupportToolpathFixture fixture;
    fixture.add_output(0.4, 0.2);
    fixture.add_output(0.6, 0.2);
    SupportLayer& lower = *fixture.output.front();
    SupportLayer& current = *fixture.output.back();
    install_nominal_foundation(lower);
    ExtrusionPath path = foundation_test_path();
    Foundation expected = Foundation::MissingLayer;

    SECTION("empty prior toolpaths are not evidence of a printed foundation") { lower.support_fills.clear(); }
    SECTION("missing prior support islands") { lower.support_islands.clear(); }
    SECTION("a real vertical gap is not an approximate contact") { lower.print_z = 0.38; expected = Foundation::VerticalGap; }
    SECTION("a path beginning at the bed has no prior support foundation") { path.height = 0.6f; expected = Foundation::VerticalGap; }
    SECTION("a true lateral overhang beyond the nominal region") {
        path = foundation_test_path(0.2f, 1., 13.);
        expected = Foundation::OutsideRegion;
    }
    SECTION("an island hole cannot be treated as supported material") {
        lower.support_islands.front().holes.emplace_back(Points{
            Point::new_scale(5., 5.), Point::new_scale(5., 7.),
            Point::new_scale(7., 7.), Point::new_scale(7., 5.)});
        expected = Foundation::OutsideRegion;
    }
    CHECK(FlushReceiver::evaluate_support_foundation(
        path, current, *fixture.object, foundation_reference_spacing()) == expected);
}

TEST_CASE("Foundation uses generator spacing instead of recomputing spacing at each path height",
          "[SupportFlushSource][SupportReceiverFoundation]")
{
    const float height = GENERATE(0.1f, 0.3f);
    const double reference_spacing = foundation_reference_spacing();
    const double path_spacing = Flow(0.44f, height, 0.4f).spacing();
    SupportToolpathFixture fixture;
    fixture.add_output(1. - double(height), 0.2);
    fixture.add_output(1., 0.1);
    install_nominal_foundation(*fixture.output.front());

    // For a thin source, a recomputed spacing is too wide and falsely rejects
    // the generator's valid inset. For a thick source it is too narrow and can
    // falsely accept a real nominal-region overhang. Keep both counterexamples.
    const bool thin = height < 0.2f;
    const double end = thin ? 12. - reference_spacing * 0.5 - 0.001 :
                              12. - path_spacing * 0.5 - 0.001;
    ExtrusionPath path = foundation_test_path(height);
    // Butt caps do not expand a horizontal line's X endpoints. A vertical line
    // makes the right edge a lateral boundary, where the spacing radius matters.
    path.polyline = Polyline(Points{Point::new_scale(end, 1.), Point::new_scale(end, 11.)});
    const auto& lower_region = fixture.output.front()->support_islands;
    CHECK(diff(path.polygons_covered_by_spacing(), lower_region).empty() == !thin);
    CHECK(FlushReceiver::evaluate_support_foundation(
        path, *fixture.output.back(), *fixture.object, reference_spacing) ==
        (thin ? Foundation::Supported : Foundation::OutsideRegion));
}

TEST_CASE("Nominal radius mirrors the generator integer inset without adding tolerance",
          "[SupportFlushSource][SupportReceiverFoundation]")
{
    SupportToolpathFixture fixture;
    fixture.add_output(0.4, 0.2);
    fixture.add_output(0.6, 0.2);
    install_nominal_foundation(*fixture.output.front());

    // The generator's float-to-integer inset truncates 20000.75 to 20000.
    // Clipper applied directly to the positive raw float rounds it to 20001.
    // A vertical boundary path exposes exactly that one-coordinate mismatch;
    // accepting the generator's integer footprint needs no expanded island.
    const double reference_spacing = unscale_(20000.75) * 2.;
    const float raw_radius = float(scale_(reference_spacing * 0.5));
    const coord_t integer_inset = coord_t(raw_radius);
    REQUIRE(raw_radius - float(integer_inset) > 0.5f);
    const coord_t right_edge = coord_t(scale_(12.));
    ExtrusionPath path = foundation_test_path();
    path.polyline = Polyline(Points{
        Point(right_edge - integer_inset, coord_t(scale_(1.))),
        Point(right_edge - integer_inset, coord_t(scale_(11.)))});
    const Polygons raw_outside = diff(offset(path.polyline, raw_radius),
                                      fixture.output.front()->support_islands);
    REQUIRE_FALSE(raw_outside.empty());
    const BoundingBox outside_bounds = get_extents(raw_outside);
    CHECK(outside_bounds.min.x() == right_edge);
    CHECK(outside_bounds.max.x() == right_edge + 1);
    CHECK(FlushReceiver::evaluate_support_foundation(
        path, *fixture.output.back(), *fixture.object, reference_spacing) == Foundation::Supported);
}

TEST_CASE("Ordinary foundation tolerates only bounded lateral slivers on intact paths",
          "[SupportReceiverFoundation][OrdinaryFoundationTolerance]")
{
    // The short right-hand leg exceeds the lower island; the long inward leg
    // keeps the total fringe small. Distance must still reject a deep notch.
    const auto sample = GENERATE(table<double, double, bool>({
        {0.4, 0.00037, true}, {0.4, 0.01, true}, {0.4, 0.019, true}, {0.4, 0.021, false},
        {0.2, 0.009, true}, {0.2, 0.011, false}, {0.8, 0.019, true}, {0.8, 0.021, false}}));
    const auto spacing = std::get<0>(sample), overhang = std::get<1>(sample);
    SupportToolpathFixture fixture;
    fixture.add_output(0.4); fixture.add_output(0.6);
    install_nominal_foundation(*fixture.output.front());
    auto path = foundation_test_path();
    const double x = 12. - spacing * .5 + overhang;
    path.polyline = Polyline({Point::new_scale(x, 5.), Point::new_scale(x, 6.),
                             Point::new_scale(6., 6.), Point::new_scale(6., 11.)});
    const auto original = FlushReceiver::support_receiver_entity_fingerprint(path);
    const auto lower = fixture.output.front()->support_islands;
    const auto result = FlushReceiver::evaluate_support_foundation(path, *fixture.output.back(),
                                                                  *fixture.object, spacing);
    CHECK(result == (std::get<2>(sample) ? Foundation::Supported : Foundation::OutsideRegion));
    CHECK(FlushReceiver::support_receiver_entity_fingerprint(path) == original);
    CHECK(diff(fixture.output.front()->support_islands, lower).empty());
    CHECK(diff(lower, fixture.output.front()->support_islands).empty());
}

TEST_CASE("Ordinary tolerance cannot erase gaps holes or extensive unsupported fringes",
          "[SupportReceiverFoundation][OrdinaryFoundationTolerance]")
{
    SupportToolpathFixture fixture;
    fixture.add_output(0.4); fixture.add_output(0.6);
    auto& lower = *fixture.output.front();
    install_nominal_foundation(lower);
    auto path = foundation_test_path();
    SECTION("a shallow fringe along the whole path exceeds the area limit") {
        path.polyline = Polyline({Point::new_scale(11.81, 1.), Point::new_scale(11.81, 11.)});
    }
    SECTION("a narrow interior hole is not filled by the allowance") {
        lower.support_islands.front().holes.emplace_back(Points{
            Point::new_scale(5.995, 5.), Point::new_scale(5.995, 7.),
            Point::new_scale(6.005, 7.), Point::new_scale(6.005, 5.)});
    }
    SECTION("nearby islands are not joined across a real centerline gap") {
        lower.support_islands = {ExPolygon(support_rectangle(0., 5.995)),
                                 ExPolygon(support_rectangle(6.005, 12.))};
    }
    CHECK(FlushReceiver::evaluate_support_foundation(path, *fixture.output.back(),
        *fixture.object, .4) == Foundation::OutsideRegion);
}

TEST_CASE("Ordinary arc tolerance keeps a conservative curved footprint and native motion",
          "[SupportReceiverFoundation][OrdinaryFoundationTolerance]")
{
    const bool large = GENERATE(false, true);
    SupportToolpathFixture fixture;
    fixture.add_output(.4); fixture.add_output(.6);
    install_nominal_foundation(*fixture.output.front());
    auto path = foundation_test_path();
    // A right semicircle reaches its largest X at the interior of the arc.
    // Both endpoints and the chord stay inside even when the arc is too far out.
    const double center_x = 10.8 + (large ? .06 : .01);
    const Point center = Point::new_scale(center_x, 6.);
    path.polyline.points = {Point::new_scale(center_x, 5.), Point::new_scale(center_x, 7.)};
    path.polyline.fitting_result = {{0, 1, EMovePathType::Arc_move_ccw,
        ArcSegment(center, scale_(1.), path.first_point(), path.last_point(), ArcDirection::Arc_Dir_CCW)}};
    const auto original = FlushReceiver::support_receiver_entity_fingerprint(path);
    REQUIRE(original != 0);
    CHECK(FlushReceiver::evaluate_support_foundation(path, *fixture.output.back(), *fixture.object, .4) ==
          (large ? Foundation::OutsideRegion : Foundation::Supported));
    CHECK(FlushReceiver::support_receiver_entity_fingerprint(path) == original);
    CHECK(FlushReceiver::receiver_motion_has_arcs(path.polyline));
}

TEST_CASE("Unproven body geometry cannot acquire a support foundation",
          "[SupportFlushSource][SupportReceiverFoundation]")
{
    SupportToolpathFixture fixture;
    fixture.add_output(0.4, 0.2);
    fixture.add_output(0.6, 0.2);
    install_nominal_foundation(*fixture.output.front());
    ExtrusionPath path = foundation_test_path();
    double spacing = foundation_reference_spacing();

    SECTION("protected execution role") { path = foundation_test_path(0.2f, 1., 11., erSupportMaterialInterface); }
    SECTION("nonfinite extrusion height") { path.height = std::numeric_limits<float>::quiet_NaN(); }
    SECTION("zero extrusion flow") { path.mm3_per_mm = 0.; }
    SECTION("a point is not an extrusion") { path.polyline.points.resize(1); }
    SECTION("nonfinite reference spacing") { spacing = std::numeric_limits<double>::infinity(); }
    SECTION("a null descendant cannot be ignored") {
        ExtrusionEntityCollection group;
        group.append(path, Source::BodyInfill);
        group.entities.push_back(nullptr);
        CHECK(FlushReceiver::evaluate_support_foundation(
            group, *fixture.output.back(), *fixture.object, spacing) == Foundation::UnsupportedGeometry);
        return;
    }
    CHECK(FlushReceiver::evaluate_support_foundation(
        path, *fixture.output.back(), *fixture.object, spacing) == Foundation::UnsupportedGeometry);
}
