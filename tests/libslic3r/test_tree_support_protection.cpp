#include <catch2/catch.hpp>

#include "libslic3r/FDM/FlushReceiver/Support.hpp"
#include "libslic3r/FDM/FlushReceiver/Plan.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Layer.hpp"

#include <algorithm>
#include <memory>
#include <limits>
#include <vector>

using namespace Slic3r;

namespace {
// Protection closure is a read-only geometry/producer contract. It does not
// need a printer, tool sequence, instance receipt or a full slice operation.
// The public derived constructor gives these tests an owning, ordinary layer;
// production still creates SupportLayer only through PrintObject/TreeSupport.
struct ProtectionLayer : SupportLayer {
    ProtectionLayer() : SupportLayer(2, 0, nullptr, 0.2, 0.6, 0.5)
    {
        support_type = stInnerTree;
        tree_receiver_metadata = std::make_unique<TreeSupportReceiverMetadata>();
        tree_receiver_metadata->resolved_style = smsTreeHybrid;
    }
    ~ProtectionLayer() override = default;
};

ExPolygon rectangle(double xmin, double ymin, double xmax, double ymax)
{
    return ExPolygon(Polygon(Points{Point::new_scale(xmin, ymin), Point::new_scale(xmax, ymin),
        Point::new_scale(xmax, ymax), Point::new_scale(xmin, ymax)}));
}

ExtrusionPath linear_path(double x1, double y1, double x2, double y2,
                          ExtrusionRole role = erSupportMaterial)
{
    const Flow flow(0.44f, 0.2f, 0.4f);
    ExtrusionPath path(role, flow.mm3_per_mm(), flow.width(), flow.height());
    path.polyline = Polyline(Points{Point::new_scale(x1, y1), Point::new_scale(x2, y2)});
    return path;
}

struct ProtectionFixture {
    ProtectionLayer layer;

    std::size_t add_region(ExPolygon polygon, TreeReceiverRegionKind kind = TreeReceiverRegionKind::Base)
    {
        TreeReceiverRegion region;
        region.nominal_region = std::move(polygon);
        region.kind = kind;
        region.has_generated_structure = true;
        auto& regions = layer.tree_receiver_metadata->regions;
        regions.push_back(std::move(region));
        return regions.size() - 1;
    }

    void record(std::size_t root, std::size_t region, SupportFlushPathSource source)
    {
        REQUIRE(root < layer.support_fills.size());
        TreeReceiverGeneratedEntity producer;
        producer.entity = layer.support_fills.entities[root];
        producer.source = source;
        producer.region_index = region;
        producer.reference_spacing = Flow(0.44f, 0.2f, 0.4f).spacing();
        producer.fill_pattern = ipSupportBase;
        producer.node_type = 2;
        producer.dependency = TreeReceiverDependency::None;
        producer.detachable = source == SupportFlushPathSource::TreeBodyInfill;
        producer.generation_rejections = TreeReceiverRejection::None;
        producer.complete_region_mapping = true;
        layer.tree_receiver_metadata->generated_entities.push_back(producer);
    }

    std::size_t add_root(const ExtrusionEntity& entity, std::size_t region, SupportFlushPathSource source)
    {
        const std::size_t index = layer.support_fills.size();
        layer.support_fills.append(entity);
        record(index, region, source);
        return index;
    }

    std::size_t body(std::size_t region, double xmin = 0., double ymin = 0.)
    { return add_root(linear_path(xmin + 1., ymin + 6., xmin + 11., ymin + 6.), region, SupportFlushPathSource::TreeBodyInfill); }

    std::size_t guard(std::size_t region, double xmin = 0., double ymin = 0.)
    { return add_root(linear_path(xmin + 1., ymin + 3., xmin + 11., ymin + 3., erSupportMaterialInterface),
                      region, SupportFlushPathSource::Interface); }

    void finalize() { FlushReceiver::finalize_tree_receiver_metadata(layer); }

    const TreeReceiverProtectionProof& proof(std::size_t body_root)
    {
        const auto* result = FlushReceiver::tree_receiver_protection(layer, body_root);
        REQUIRE(result != nullptr);
        REQUIRE(result->source_generation != 0);
        REQUIRE(result->geometry_fingerprint != 0);
        REQUIRE(FlushReceiver::validate_tree_protection_metadata(layer, result->source_generation));
        REQUIRE(FlushReceiver::validate_tree_receiver_protection(layer, body_root, result->source_generation,
                                                                 result->geometry_fingerprint, true));
        return *result;
    }
};

std::vector<std::size_t> root_indices(const TreeReceiverProtectionProof& proof)
{
    std::vector<std::size_t> result;
    for (const auto& root : proof.roots)
        result.push_back(root.root_index);
    return result;
}
}

TEST_CASE("A distant intact ordered roof does not close an unrelated tree region window",
          "[TreeSupportReceiver][TreeProtection][TreeProtectionWindow]")
{
    const bool complete_mapping = GENERATE(false, true);
    ProtectionFixture fixture;
    const auto base = fixture.add_region(rectangle(0., 0., 12., 12.));
    const auto roof = fixture.add_region(rectangle(30., 0., 42., 12.), TreeReceiverRegionKind::Roof);
    const auto body = fixture.body(base);
    auto loop_path = linear_path(31., 1., 41., 1., erSupportMaterialInterface);
    loop_path.polyline = Polyline(Points{Point::new_scale(31., 1.), Point::new_scale(41., 1.),
        Point::new_scale(41., 11.), Point::new_scale(31., 11.), Point::new_scale(31., 1.)});
    ExtrusionEntityCollection ordered_roof;
    ordered_roof.no_sort = true;
    ordered_roof.append(ExtrusionLoop(loop_path));
    ordered_roof.append(linear_path(31., 6., 41., 6., erSupportMaterialInterface));
    const auto roof_root = fixture.add_root(ordered_roof, roof, SupportFlushPathSource::Interface);
    fixture.layer.tree_receiver_metadata->generated_entities.back().complete_region_mapping = complete_mapping;
    const auto* original = fixture.layer.support_fills.entities[roof_root];
    const auto original_hash = FlushReceiver::tree_support_entity_fingerprint(*original);
    fixture.finalize();
    const auto& proof = fixture.proof(body);
    CHECK(proof.region_scoped == complete_mapping);
    if (complete_mapping) {
        CHECK(proof.roots.empty());
        CHECK(proof.component_id != fixture.layer.tree_receiver_metadata->protection_region_components[roof]);
    } else {
        CHECK(root_indices(proof) == std::vector<std::size_t>{roof_root});
    }
    CHECK(fixture.layer.support_fills.entities[roof_root] == original);
    CHECK(FlushReceiver::tree_support_entity_fingerprint(*original) == original_hash);
    const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(original);
    REQUIRE(collection != nullptr);
    CHECK(collection->no_sort);
    REQUIRE(collection->size() == 2);
    CHECK(dynamic_cast<const ExtrusionLoop*>(collection->entities.front()) != nullptr);
    CHECK(dynamic_cast<const ExtrusionPath*>(collection->entities.back()) != nullptr);
}

TEST_CASE("Overlapping shared-edge and shared-point source domains retain related protection",
          "[TreeSupportReceiver][TreeProtection][TreeProtectionWindow]")
{
    const int relation = GENERATE(0, 1, 2);
    ProtectionFixture fixture;
    const auto base = fixture.add_region(rectangle(0., 0., 12., 12.));
    const double x = relation == 0 ? 11. : 12.;
    const double y = relation == 2 ? 12. : 0.;
    const auto roof = fixture.add_region(rectangle(x, y, x + 12., y + 12.), TreeReceiverRegionKind::Roof);
    const auto body = fixture.body(base);
    const auto guard = fixture.guard(roof, x, y);
    fixture.finalize();
    const auto& proof = fixture.proof(body);
    CHECK(proof.region_scoped);
    CHECK(root_indices(proof) == std::vector<std::size_t>{guard});
    CHECK(proof.component_id == fixture.layer.tree_receiver_metadata->protection_region_components[roof]);
}

TEST_CASE("Hole containment alone does not associate separate tree producers",
          "[TreeSupportReceiver][TreeProtection][TreeProtectionWindow]")
{
    const bool swept_path_crosses_hole = GENERATE(false, true);
    ProtectionFixture fixture;
    auto ring = rectangle(0., 0., 30., 30.);
    Polygon hole = rectangle(10., 10., 20., 20.).contour;
    hole.make_clockwise();
    ring.holes.push_back(std::move(hole));
    const auto base = fixture.add_region(std::move(ring));
    const auto roof = fixture.add_region(rectangle(12., 12., 18., 18.), TreeReceiverRegionKind::Roof);
    const auto body = fixture.add_root(linear_path(1., 5., 8., 5.), base, SupportFlushPathSource::TreeBodyInfill);
    const auto guard = fixture.add_root(linear_path(swept_path_crosses_hole ? 8. : 13., 15.,
        swept_path_crosses_hole ? 22. : 17., 15., erSupportMaterialInterface), roof, SupportFlushPathSource::Interface);
    fixture.finalize();
    const auto& proof = fixture.proof(body);
    CHECK(proof.region_scoped);
    if (swept_path_crosses_hole)
        CHECK(root_indices(proof) == std::vector<std::size_t>{guard});
    else
        CHECK(proof.roots.empty());
}

TEST_CASE("Actual extrusion width closes a gap missed by source polygons and centerlines",
          "[TreeSupportReceiver][TreeProtection][TreeProtectionWindow]")
{
    ProtectionFixture fixture;
    const auto base = fixture.add_region(rectangle(0., 0., 12., 12.));
    const auto roof = fixture.add_region(rectangle(12.1, 0., 24.1, 12.), TreeReceiverRegionKind::Roof);
    const auto body = fixture.body(base);
    // The centerline remains outside the base, but its actual 0.44 mm width
    // overlaps it. Bounding-box or nominal-only separation would be unsafe.
    const auto guard = fixture.add_root(linear_path(12.1, 1., 12.1, 11., erSupportMaterialInterface),
                                        roof, SupportFlushPathSource::Interface);
    fixture.finalize();
    const auto& proof = fixture.proof(body);
    CHECK(proof.region_scoped);
    CHECK(root_indices(proof) == std::vector<std::size_t>{guard});
}

TEST_CASE("Shared whole roots join every producer owner through transitive protection closure",
          "[TreeSupportReceiver][TreeProtection][TreeProtectionWindow]")
{
    ProtectionFixture fixture;
    const auto base = fixture.add_region(rectangle(0., 0., 12., 12.));
    const auto middle = fixture.add_region(rectangle(30., 0., 42., 12.), TreeReceiverRegionKind::Roof);
    const auto far = fixture.add_region(rectangle(60., 0., 72., 12.), TreeReceiverRegionKind::Floor);
    const auto body = fixture.body(base);
    const auto first = fixture.guard(base);
    fixture.record(first, middle, SupportFlushPathSource::Interface);
    const auto second = fixture.guard(far, 60.);
    fixture.record(second, middle, SupportFlushPathSource::Interface);
    fixture.finalize();
    const auto& proof = fixture.proof(body);
    CHECK(proof.region_scoped);
    CHECK((root_indices(proof) == std::vector<std::size_t>{first, second}));
    CHECK(fixture.layer.tree_receiver_metadata->protection_region_components[base] ==
          fixture.layer.tree_receiver_metadata->protection_region_components[far]);
}

TEST_CASE("Uncertain provenance and cross-root obligations retain the complete global guard set",
          "[TreeSupportReceiver][TreeProtection][TreeProtectionWindow]")
{
    const int uncertainty = GENERATE(0, 1, 2, 3, 4, 5, 6, 7);
    ProtectionFixture fixture;
    const auto base = fixture.add_region(rectangle(0., 0., 12., 12.));
    const auto roof = fixture.add_region(rectangle(30., 0., 42., 12.), TreeReceiverRegionKind::Roof);
    const auto body = fixture.body(base);
    const auto guard = fixture.guard(roof, 30.);
    auto& producer = fixture.layer.tree_receiver_metadata->generated_entities.back();
    if (uncertainty == 0) producer.source = SupportFlushPathSource::Unknown;
    if (uncertainty == 1) producer.source = SupportFlushPathSource::Mixed;
    if (uncertainty == 2) producer.source = SupportFlushPathSource::TreeRepair;
    if (uncertainty == 3) fixture.layer.support_fills.no_sort = true;
    if (uncertainty == 4) producer.dependency = TreeReceiverDependency::OrderedAncestor;
    if (uncertainty == 5) producer.complete_region_mapping = false;
    if (uncertainty == 6) fixture.layer.tree_receiver_metadata->generated_entities.pop_back();
    if (uncertainty == 7) producer.source = SupportFlushPathSource::Transition;
    fixture.finalize();
    const auto& proof = fixture.proof(body);
    CHECK_FALSE(proof.region_scoped);
    CHECK(root_indices(proof) == std::vector<std::size_t>{guard});
    CHECK(fixture.layer.tree_receiver_metadata->protection_global_fallback);
}

TEST_CASE("Regional protection seal detects changes outside the candidate component",
          "[TreeSupportReceiver][TreeProtection][TreeProtectionWindow]")
{
    ProtectionFixture fixture;
    const auto base = fixture.add_region(rectangle(0., 0., 12., 12.));
    const auto roof = fixture.add_region(rectangle(30., 0., 42., 12.), TreeReceiverRegionKind::Roof);
    const auto body = fixture.body(base);
    const auto guard = fixture.guard(roof, 30.);
    fixture.finalize();
    const auto generation = fixture.proof(body).source_generation;
    REQUIRE(fixture.proof(body).roots.empty());
    SECTION("unrelated executable geometry changed") {
        auto* path = dynamic_cast<ExtrusionPath*>(fixture.layer.support_fills.entities[guard]);
        REQUIRE(path != nullptr);
        path->polyline.points.front().x() += 100;
    }
    SECTION("unrelated source identity was removed") {
        fixture.layer.tree_receiver_metadata->generated_entities.pop_back();
    }
    SECTION("an unrelated source became unknown") {
        fixture.layer.support_fills.set_support_flush_source(guard, guard + 1, SupportFlushPathSource::Unknown);
    }
    SECTION("source polygon facts changed") {
        fixture.layer.tree_receiver_metadata->regions[roof].nominal_region.contour.points.front().x() += 100;
    }
    SECTION("a proof from an old generation was retained") {
        fixture.finalize();
    }
    CHECK_FALSE(FlushReceiver::validate_tree_protection_metadata(fixture.layer, generation));
    CHECK_FALSE(FlushReceiver::validate_tree_receiver_protection(fixture.layer, body, generation));
}

TEST_CASE("Protection recipes cannot lose roots stamps or their complete global fallback",
          "[TreeSupportReceiver][TreeProtection][TreeProtectionWindow]")
{
    ProtectionFixture fixture;
    const auto base = fixture.add_region(rectangle(0., 0., 12., 12.));
    const auto roof = fixture.add_region(rectangle(0., 0., 12., 12.), TreeReceiverRegionKind::Roof);
    const auto body = fixture.body(base);
    fixture.guard(roof);
    fixture.finalize();
    const auto& initial = fixture.proof(body);
    const auto generation = initial.source_generation;
    const auto stamp = initial.geometry_fingerprint;
    const auto descriptor = FlushReceiver::tree_receiver_descriptor(fixture.layer, body);
    REQUIRE(descriptor != nullptr);
    auto& metadata = *fixture.layer.tree_receiver_metadata;
    SECTION("a related protected root was omitted") {
        metadata.protection_proofs[descriptor->protection_index].roots.clear();
    }
    SECTION("a valid empty-looking proof has no stamp") {
        metadata.protection_proofs[descriptor->protection_index].geometry_fingerprint = 0;
    }
    SECTION("a related root changed after the layer seal was checked") {
        auto* path = dynamic_cast<ExtrusionPath*>(fixture.layer.support_fills.entities.back());
        REQUIRE(path != nullptr);
        path->polyline.points.back().y() += 100;
    }
    SECTION("the complete root container lost an entity") {
        fixture.layer.support_fills.remove(fixture.layer.support_fills.size() - 1);
    }
    SECTION("a region-scoped proof was relabeled global") {
        metadata.protection_proofs[descriptor->protection_index].region_scoped = false;
    }
    SECTION("the proof array is absent") {
        metadata.protection_proofs.clear();
    }
    CHECK_FALSE(FlushReceiver::validate_tree_receiver_protection(fixture.layer, body, generation, stamp));
}

TEST_CASE("Receiver credit uses the complete leaf E quantization bound and rejects unknown counts",
          "[TreeSupportReceiver][ReceiverCapacity]")
{
    std::size_t steps = 0;
    REQUIRE(FlushReceiver::accumulate_receiver_e_quantization_steps(2, steps));
    CHECK(steps == 8); // A single native segment, including terminal recovery.
    REQUIRE(FlushReceiver::accumulate_receiver_e_quantization_steps(3, steps));
    CHECK(steps == 18); // A second leaf adds its own terminal allowance.
    const double area = std::acos(-1.) * 1.75 * 1.75 / 4.;
    const double margin = 18. * 1e-5 * area;
    CHECK(FlushReceiver::receiver_available_credit_mm3(10., steps, area) == Approx(10. - margin));
    CHECK(FlushReceiver::receiver_available_credit_mm3(20., steps, area) == Approx(20. - margin));
    // Nominal volume already contains print/filament flow. Doubling it must not
    // double the rounding allowance, which is expressed in physical filament E.
    CHECK(FlushReceiver::receiver_available_credit_mm3(20., steps, area) -
          FlushReceiver::receiver_available_credit_mm3(10., steps, area) == Approx(10.));
    CHECK(FlushReceiver::receiver_available_credit_mm3(10., 0, area) == 0.);
    CHECK(FlushReceiver::receiver_available_credit_mm3(margin * 0.5, steps, area) == 0.);
    CHECK(FlushReceiver::receiver_available_credit_mm3(10., steps, 0.) == 0.);
    CHECK(FlushReceiver::receiver_available_credit_mm3(std::numeric_limits<double>::infinity(), steps, area) == 0.);
    CHECK(FlushReceiver::receiver_available_credit_mm3(10., steps,
          std::numeric_limits<double>::infinity()) == 0.);
}

TEST_CASE("Malformed or overflowing leaf counts cannot supply a partial receiver precision proof",
          "[TreeSupportReceiver][ReceiverCapacity]")
{
    std::size_t steps = 8;
    CHECK_FALSE(FlushReceiver::accumulate_receiver_e_quantization_steps(1, steps));
    CHECK(steps == 8);
    CHECK_FALSE(FlushReceiver::accumulate_receiver_e_quantization_steps(
        std::numeric_limits<std::size_t>::max(), steps));
    CHECK(steps == 8);
    steps = std::numeric_limits<std::size_t>::max() - 7;
    const auto prefix = steps;
    CHECK_FALSE(FlushReceiver::accumulate_receiver_e_quantization_steps(2, steps));
    CHECK(steps == prefix);
    // Production callers drop the whole source after false; they may not use
    // this unchanged prefix to represent a successfully counted complete group.
}

TEST_CASE("Cooling-domain edits invalidate regional protection and source generations",
          "[TreeSupportReceiver][TreeProtection][TreeCoolingDomain]")
{
    ProtectionFixture fixture;
    const auto base = fixture.add_region(rectangle(0., 0., 12., 12.));
    const auto roof = fixture.add_region(rectangle(30., 0., 42., 12.), TreeReceiverRegionKind::Roof);
    const auto body = fixture.body(base);
    fixture.guard(roof, 30.);
    auto& metadata = *fixture.layer.tree_receiver_metadata;
    metadata.cooling_domain.complete = true;
    metadata.cooling_domain.regions.push_back(rectangle(60., 0., 72., 12.));
    fixture.finalize();
    const auto generation = fixture.proof(body).source_generation;
    const auto descriptor = FlushReceiver::tree_receiver_descriptor(fixture.layer, body);
    REQUIRE(descriptor != nullptr);
    REQUIRE(descriptor->cooling_status == TreeReceiverCoolingStatus::Clear);
    REQUIRE(fixture.proof(body).roots.empty());
    SECTION("a new near-body cooling zone appears") {
        metadata.cooling_domain.regions.push_back(rectangle(0., 5., 12., 7.));
    }
    SECTION("an unrelated cooling zone changes while the local body remains far away") {
        metadata.cooling_domain.regions.front().contour.points.front().x() += 100;
    }
    SECTION("complete cooling provenance becomes unknown") {
        metadata.cooling_domain.complete = false;
    }
    SECTION("a nonempty known domain becomes a distinct known-empty fact") {
        metadata.cooling_domain.regions.clear();
    }
    SECTION("the producer is refinalized into a new generation") {
        fixture.finalize();
    }
    // Even an edit that would still allow this body cannot reuse an old seal.
    // Export may cache an immutable layer once; it may not silently refinalize it.
    CHECK_FALSE(FlushReceiver::validate_tree_protection_metadata(fixture.layer, generation));
    CHECK_FALSE(FlushReceiver::validate_tree_receiver_protection(fixture.layer, body, generation));
}
