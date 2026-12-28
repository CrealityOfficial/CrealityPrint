#include <catch2/catch.hpp>

#include "libslic3r/FDM/FlushReceiver/Plan.hpp"
#include "libslic3r/FDM/FlushReceiver/Support.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/support_new/SupportReceiverMetadata.hpp"
#include "nlohmann/json.hpp"

#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

// Exercise the production support-cache reader, not a duplicate test decoder.
// This existing function is defined in Print.cpp, outside its local helpers.
namespace Slic3r {
void extract_support_layer(const nlohmann::json&, SupportLayer&);
}

using namespace Slic3r;
namespace {
using json = nlohmann::json;
using Source = SupportFlushPathSource;

struct SupportCacheFixture {
    Model model;
    Print print;
    PrintObject* object = nullptr;
    SupportLayer* layer = nullptr;

    SupportCacheFixture()
    {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_num_filaments(1);
        config.set_key_value("support_type", new ConfigOptionEnum<SupportType>(stTreeAuto));
        config.set_key_value("support_style", new ConfigOptionEnum<SupportMaterialStyle>(smsTreeHybrid));
        // A cache can preserve source facts but cannot recreate tree producer
        // proof, regardless of the automatic tower-off policy.
        config.set_deserialize_strict("enable_prime_tower", "0");
        ModelObject* model_object = model.add_object();
        model_object->add_volume(make_cube(2., 2., 1.))->config.set_key_value("extruder", new ConfigOptionInt(1));
        model_object->add_instance();
        print.apply(model, config);
        object = print.get_object(std::size_t(0));
        layer = object->add_support_layer(1, 1, 0.2, 0.4);
    }
};

json cached_path(json schema, json source)
{
    json path = {
        {"polyline", {{"points", json::array({0, 0, scale_(1.), 0})}, {"arc_fitting", json::array()}}},
        {"overhang_degree", 0.}, {"curve_degree", 0}, {"mm3_per_mm", 0.08},
        {"width", 0.44}, {"height", 0.2}, {"role", int(erSupportMaterial)}, {"no_extrusion", false}
    };
    return {{"entity_type", "path"}, {"paths", json::array({path})},
            {"support_flush_source_schema", std::move(schema)}, {"support_flush_source", std::move(source)}};
}

json cached_layer(json entities, SupportInnerType type = stInnerTree)
{
    return {
        {"sliced_polygons", json::array()}, {"sliced_bboxes", json::array()},
        {"overhang_polygons", json::array()}, {"overhang_bbox", json::array({0, 0, 0, 0})},
        {"support_type", int(type)}, {"support_islands", json::array()},
        {"tree_receiver_proof_schema", 0},
        {"support_fills", {{"no_sort", false}, {"entities", std::move(entities)}}}
    };
}

void check_preserved_path(const ExtrusionEntity& entity)
{
    const auto* path = dynamic_cast<const ExtrusionPath*>(&entity);
    REQUIRE(path != nullptr);
    CHECK(path->role() == erSupportMaterial);
    CHECK(path->polyline.size() == 2);
    CHECK(path->width == Approx(0.44));
    CHECK(path->height == Approx(0.2));
    CHECK(path->total_volume() == Approx(0.08));
}
}

TEST_CASE("Support cache restores every source after the final entity count is known", "[TreeFlushReceiver][Cache]")
{
    const int schema = GENERATE(1, 2);
    const std::vector<Source> expected{Source::BodyInfill, Source::Interface, Source::Unknown, Source::Mixed};
    json entities = json::array();
    for (Source source : expected)
        entities.push_back(cached_path(schema, int(source)));
    SupportCacheFixture fixture;
    extract_support_layer(cached_layer(std::move(entities), stInnerNormal), *fixture.layer);
    REQUIRE(fixture.layer->support_fills.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        CHECK(fixture.layer->support_fills.support_flush_source(i) == expected[i]);
        check_preserved_path(*fixture.layer->support_fills.entities[i]);
    }
}

TEST_CASE("Schema one never upgrades persisted values into new tree provenance", "[TreeFlushReceiver][Cache][Legacy]")
{
    const Source source = GENERATE(Source::TreeBodyInfill, Source::TreeBranchShell, Source::TreeRepair);
    SupportCacheFixture fixture;
    extract_support_layer(cached_layer(json::array({cached_path(1, int(source))})), *fixture.layer);
    REQUIRE(fixture.layer->support_fills.size() == 1);
    CHECK(fixture.layer->support_fills.support_flush_source(0) == Source::Unknown);
    CHECK(fixture.layer->tree_receiver_metadata == nullptr);
    check_preserved_path(*fixture.layer->support_fills.entities.front());
}

TEST_CASE("Cached tree tags retain paths but cannot recreate receiver proof", "[TreeFlushReceiver][Cache]")
{
    const Source source = GENERATE(Source::TreeBodyInfill, Source::TreeBranchShell, Source::TreeRepair);
    SupportCacheFixture fixture;
    // A reused target or forged optional cache fields cannot carry an old
    // generation or entity pointer into a new support vector.
    fixture.layer->tree_receiver_metadata = std::make_unique<TreeSupportReceiverMetadata>();
    fixture.layer->tree_receiver_metadata->finalized = true;
    fixture.layer->tree_receiver_metadata->source_generation = 123;
    json encoded = cached_layer(json::array({cached_path(2, int(source))}));
    encoded["tree_receiver_proof_schema"] = 99;
    encoded["tree_receiver_metadata"] = {{"finalized", true}, {"source_generation", 123}};
    extract_support_layer(encoded, *fixture.layer);
    REQUIRE(fixture.layer->support_fills.size() == 1);
    CHECK(fixture.layer->support_fills.support_flush_source(0) == source);
    CHECK(fixture.layer->tree_receiver_metadata == nullptr);
    check_preserved_path(*fixture.layer->support_fills.entities.front());

    FlushReceiver::finalize_tree_receiver_metadata(*fixture.layer);
    CHECK(fixture.layer->tree_receiver_metadata == nullptr);
    CHECK(FlushReceiver::tree_receiver_descriptor(*fixture.layer, 0) == nullptr);
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, *fixture.layer, 0) ==
          FlushReceiver::FoundationResult::UnsupportedGeometry);
    FlushReceiver::QualificationAudit audit;
    // No adapter candidates means no tree credit can enter the shared ledger;
    // its already-tested external budget therefore remains fully available.
    CHECK(FlushReceiver::collect_tree_support_groups(*fixture.object, *fixture.layer, audit).empty());
}

TEST_CASE("Malformed optional cache qualification fields fail closed without dropping geometry", "[TreeFlushReceiver][Cache]")
{
    struct InvalidCase { json schema; json source; };
    const std::vector<InvalidCase> cases{
        {0, int(Source::BodyInfill)}, {3, int(Source::BodyInfill)},
        {"2", int(Source::TreeBodyInfill)}, {2.5, int(Source::TreeBodyInfill)},
        {true, int(Source::BodyInfill)}, {2, -1}, {2, 500},
        {2, std::numeric_limits<std::uint64_t>::max()}, {2, "15"},
        {2, 15.0}, {2, true}, {nullptr, int(Source::BodyInfill)}, {2, nullptr}
    };
    for (std::size_t i = 0; i < cases.size(); ++i) {
        INFO("malformed optional fields case " << i);
        SupportCacheFixture fixture;
        CHECK_NOTHROW(extract_support_layer(cached_layer(json::array({cached_path(cases[i].schema, cases[i].source)})),
                                           *fixture.layer));
        REQUIRE(fixture.layer->support_fills.size() == 1);
        CHECK(fixture.layer->support_fills.support_flush_source(0) == Source::Unknown);
        CHECK(fixture.layer->tree_receiver_metadata == nullptr);
        check_preserved_path(*fixture.layer->support_fills.entities.front());
    }
    SupportCacheFixture legacy;
    json untagged = cached_path(2, int(Source::BodyInfill));
    untagged.erase("support_flush_source_schema");
    untagged.erase("support_flush_source");
    extract_support_layer(cached_layer(json::array({untagged})), *legacy.layer);
    CHECK(legacy.layer->support_fills.support_flush_source(0) == Source::Unknown);
}
