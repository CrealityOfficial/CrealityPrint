#include <catch2/catch.hpp>

#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/support_new/SupportCommon.hpp"

#include "test_data.hpp" // get access to init_print, etc

using namespace Slic3r::Test;
using namespace Slic3r;

static TriangleMesh sloped_overhang_mesh()
{
    const std::vector<Vec2f> profile{{0, 0}, {5, 0}, {5, 5}, {25, 10}, {25, 14}, {5, 14}, {0, 14}};
    std::vector<Vec3f> vertices;
    for (float y : {0.f, 14.f})
        for (const Vec2f &point : profile)
            vertices.emplace_back(point.x(), y, point.y());

    const int n = int(profile.size());
    const std::vector<Vec3i32> cap{{0, 1, 2}, {0, 2, 5}, {0, 5, 6}, {2, 3, 4}, {2, 4, 5}};
    std::vector<Vec3i32> faces = cap;
    for (const Vec3i32 &face : cap)
        faces.emplace_back(face.z() + n, face.y() + n, face.x() + n);
    for (int i = 0; i < n; ++i) {
        const int j = (i + 1) % n;
        faces.emplace_back(j, i, i + n);
        faces.emplace_back(j, i + n, j + n);
    }
    return TriangleMesh(std::move(vertices), std::move(faces));
}

TEST_CASE("Independent support layers use the requested height", "[SupportMaterial]")
{
    const double support_height = GENERATE(0.16, 0.24);
    const bool tree_support = GENERATE(false, true);
    CAPTURE(support_height, tree_support);
    TriangleMesh mesh = tree_support ? sloped_overhang_mesh() : Slic3r::Test::mesh(TestMesh::cube_with_hole);
    if (!tree_support)
        mesh.rotate_x(float(PI / 2.));

    Print print;
    Model model;
    init_print({mesh}, print, model, {
        {"printable_area", "-100x-100,100x-100,100x100,-100x100"},
        {"nozzle_diameter", "0.4"},
        {"filament_map", "1"},
        {"filament_map_2", "0"},
        {"filament_map_mode", "Manual"},
        {"support_filament_nozzle_mapping", true},
        {"wall_filament", 1},
        {"sparse_infill_filament", 1},
        {"solid_infill_filament", 1},
        {"enable_prime_tower", false},
        {"layer_change_gcode", "G92 E0"},
        {"enable_support", true},
        {"support_type", tree_support ? "tree(auto)" : "normal(auto)"},
        {"support_style", tree_support ? "tree_hybrid" : "grid"},
        {"support_threshold_angle", 45},
        {"bridge_no_support", false},
        {"thick_bridges", false},
        {"layer_height", 0.08},
        {"support_top_z_distance", 0.16},
        {"support_bottom_z_distance", 0.16},
        {"independent_support_layer_height", true},
        {"support_layer_height", support_height}
    });
    const auto validation = print.validate();
    INFO(validation.string);
    REQUIRE(validation.string.empty());
    print.process();

    const PrintObject *object = print.objects().front();
    REQUIRE(object->slicing_parameters().layer_height == Approx(0.08));
    const auto layers = object->support_layers();
    REQUIRE_FALSE(layers.empty());
    const auto at_target = std::count_if(layers.begin(), layers.end(), [support_height](const SupportLayer *layer) {
        return !layer->support_fills.entities.empty() && std::abs(layer->height - support_height) < EPSILON;
    });
    CHECK(at_target > 1);
    if (tree_support) {
        const coordf_t first_z = object->layers().front()->print_z;
        for (const SupportLayer *layer : layers) {
            if (layer->support_fills.entities.empty() || layer->print_z <= first_z + EPSILON)
                continue;
            CAPTURE(layer->print_z);
            CHECK(layer->height == Approx(support_height));
            const double step = (layer->print_z - first_z) / support_height;
            CHECK(step == Approx(std::round(step)));
        }
    }
}

TEST_CASE("Independent support layer spans preserve contact boundaries", "[SupportMaterial]")
{
    const SupportLayerSpan exact(0.72, 0.3, 0.24, 0.08);
    REQUIRE(exact.count == 3);
    CHECK(exact.height(0) == Approx(0.24));
    CHECK(exact.height(2) == Approx(0.24));

    const SupportLayerSpan short_tail(0.75, 0.3, 0.24, 0.08);
    REQUIRE(short_tail.count == 4);
    CHECK(short_tail.height(1) == Approx(0.24));
    CHECK(short_tail.height(2) == Approx(0.135));
    CHECK(short_tail.height(3) == Approx(0.135));
    CHECK(short_tail.offset(3) + short_tail.height(3) == Approx(0.75));

    const SupportLayerSpan automatic(0.75, 0.3, 0., 0.08);
    REQUIRE(automatic.count == 3);
    CHECK(automatic.height(0) == Approx(0.25));
    CHECK(automatic.height(2) == Approx(0.25));
}

TEST_CASE("SupportMaterial: Three raft layers created", "[SupportMaterial]")
{
	Slic3r::Print print;
	Slic3r::Test::init_and_process_print({ TestMesh::cube_20x20x20 }, print, {
		{ "support_material", 1 },
		{ "raft_layers",      3 }
		});
    REQUIRE(print.objects().front()->support_layers().size() == 3);
}

SCENARIO("SupportMaterial: support_layers_z and contact_distance", "[SupportMaterial]")
{
    // Box h = 20mm, hole bottom at 5mm, hole height 10mm (top edge at 15mm).
    TriangleMesh mesh = Slic3r::Test::mesh(Slic3r::Test::TestMesh::cube_with_hole);
    mesh.rotate_x(float(M_PI / 2));
//    mesh.write_binary("d:\\temp\\cube_with_hole.stl");

	auto check = [](Slic3r::Print &print, bool &first_support_layer_height_ok, bool &layer_height_minimum_ok, bool &layer_height_maximum_ok, bool &top_spacing_ok)
	{
        ConstSupportLayerPtrsAdaptor support_layers = print.objects().front()->support_layers();

		first_support_layer_height_ok = support_layers.front()->print_z == print.config().initial_layer_print_height.value;

		layer_height_minimum_ok = true;
		layer_height_maximum_ok = true;
		double min_layer_height = print.config().min_layer_height.values.front();
		double max_layer_height = print.config().nozzle_diameter.values.front();
		if (print.config().max_layer_height.values.front() > EPSILON)
			max_layer_height = std::min(max_layer_height, print.config().max_layer_height.values.front());
		for (size_t i = 1; i < support_layers.size(); ++ i) {
			if (support_layers[i]->print_z - support_layers[i - 1]->print_z < min_layer_height - EPSILON)
				layer_height_minimum_ok = false;
			if (support_layers[i]->print_z - support_layers[i - 1]->print_z > max_layer_height + EPSILON)
				layer_height_maximum_ok = false;
		}

#if 0
		double expected_top_spacing = print.default_object_config().layer_height + print.config().nozzle_diameter.get_at(0);
		bool wrong_top_spacing = 0;
        std::vector<coordf_t> top_z { 1.1 };
		for (coordf_t top_z_el : top_z) {
			// find layer index of this top surface.
			size_t layer_id = -1;
			for (size_t i = 0; i < support_z.size(); ++ i) {
				if (abs(support_z[i] - top_z_el) < EPSILON) {
					layer_id = i;
					i = static_cast<int>(support_z.size());
				}
			}

			// check that first support layer above this top surface (or the next one) is spaced with nozzle diameter
			if (abs(support_z[layer_id + 1] - support_z[layer_id] - expected_top_spacing) > EPSILON && 
				abs(support_z[layer_id + 2] - support_z[layer_id] - expected_top_spacing) > EPSILON) {
				wrong_top_spacing = 1;
			}
		}
		d = ! wrong_top_spacing;
#else
		top_spacing_ok = true;
#endif
	};

    GIVEN("A print object having one modelObject") {
        WHEN("First layer height = 0.4") {
			Slic3r::Print print;
			Slic3r::Test::init_and_process_print({ mesh }, print, {
				{ "support_material",	1 },
				{ "layer_height",		0.2 },
				{ "first_layer_height", 0.4 },
                { "dont_support_bridges", false },
			});
			bool a, b, c, d;
            check(print, a, b, c, d);
            THEN("First layer height is honored")					{ REQUIRE(a == true); }
            THEN("No null or negative support layers")				{ REQUIRE(b == true); }
            THEN("No layers thicker than nozzle diameter")			{ REQUIRE(c == true); }
//            THEN("Layers above top surfaces are spaced correctly")	{ REQUIRE(d == true); }
        }
        WHEN("Layer height = 0.2 and, first layer height = 0.3") {
			Slic3r::Print print;
			Slic3r::Test::init_and_process_print({ mesh }, print, {
				{ "support_material",	1 },
				{ "layer_height",		0.2 },
				{ "first_layer_height", 0.3 },
                { "dont_support_bridges", false },
            });
            bool a, b, c, d;
            check(print, a, b, c, d);
            THEN("First layer height is honored")					{ REQUIRE(a == true); }
            THEN("No null or negative support layers")				{ REQUIRE(b == true); }
            THEN("No layers thicker than nozzle diameter")			{ REQUIRE(c == true); }
//            THEN("Layers above top surfaces are spaced correctly")	{ REQUIRE(d == true); }
        }
        WHEN("Layer height = nozzle_diameter[0]") {
			Slic3r::Print print;
			Slic3r::Test::init_and_process_print({ mesh }, print, {
				{ "support_material",	1 },
				{ "layer_height",		0.2 },
				{ "first_layer_height", 0.3 },
                { "dont_support_bridges", false },
            });
            bool a, b, c, d;
            check(print, a, b, c, d);
            THEN("First layer height is honored")					{ REQUIRE(a == true); }
            THEN("No null or negative support layers")				{ REQUIRE(b == true); }
            THEN("No layers thicker than nozzle diameter")			{ REQUIRE(c == true); }
//            THEN("Layers above top surfaces are spaced correctly")	{ REQUIRE(d == true); }
        }
    }
}

#if 0
// Test 8.
TEST_CASE("SupportMaterial: forced support is generated", "[SupportMaterial]")
{
    // Create a mesh & modelObject.
    TriangleMesh mesh = TriangleMesh::make_cube(20, 20, 20);

    Model model = Model();
    ModelObject *object = model.add_object();
    object->add_volume(mesh);
    model.add_default_instances();
    model.align_instances_to_origin();

    Print print = Print();

    std::vector<coordf_t> contact_z = {1.9};
    std::vector<coordf_t> top_z = {1.1};
    print.default_object_config.support_material_enforce_layers = 100;
    print.default_object_config.support_material = 0;
    print.default_object_config.layer_height = 0.2;
    print.default_object_config.set_deserialize("first_layer_height", "0.3");

    print.add_model_object(model.objects[0]);
    print.objects.front()->_slice();

    SupportMaterial *support = print.objects.front()->_support_material();
    auto support_z = support->support_layers_z(contact_z, top_z, print.default_object_config.layer_height);

    bool check = true;
    for (size_t i = 1; i < support_z.size(); i++) {
        if (support_z[i] - support_z[i - 1] <= 0)
            check = false;
    }

    REQUIRE(check == true);
}

// TODO
bool test_6_checks(Print& print)
{
	bool has_bridge_speed = true;

	// Pre-Processing.
	PrintObject* print_object = print.objects.front();
	print_object->infill();
	SupportMaterial* support_material = print.objects.front()->_support_material();
	support_material->generate(print_object);
	// TODO but not needed in test 6 (make brims and make skirts).

	// Exporting gcode.
	// TODO validation found in Simple.pm


	return has_bridge_speed;
}

// Test 6.
SCENARIO("SupportMaterial: Checking bridge speed", "[SupportMaterial]")
{
    GIVEN("Print object") {
        // Create a mesh & modelObject.
        TriangleMesh mesh = TriangleMesh::make_cube(20, 20, 20);

        Model model = Model();
        ModelObject *object = model.add_object();
        object->add_volume(mesh);
        model.add_default_instances();
        model.align_instances_to_origin();

        Print print = Print();
        print.config.brim_width = 0;
        print.config.skirts = 0;
        print.config.skirts = 0;
        print.default_object_config.support_material = 1;
        print.default_region_config.top_solid_layers = 0; // so that we don't have the internal bridge over infill.
        print.default_region_config.bridge_speed = 99;
        print.config.cooling = 0;
        print.config.set_deserialize("first_layer_speed", "100%");

        WHEN("support_material_contact_distance = 0.2") {
            print.default_object_config.support_material_contact_distance = 0.2;
            print.add_model_object(model.objects[0]);

            bool check = test_6_checks(print);
            REQUIRE(check == true); // bridge speed is used.
        }

        WHEN("support_material_contact_distance = 0") {
            print.default_object_config.support_material_contact_distance = 0;
            print.add_model_object(model.objects[0]);

            bool check = test_6_checks(print);
            REQUIRE(check == true); // bridge speed is not used.
        }

        WHEN("support_material_contact_distance = 0.2 & raft_layers = 5") {
            print.default_object_config.support_material_contact_distance = 0.2;
            print.default_object_config.raft_layers = 5;
            print.add_model_object(model.objects[0]);

            bool check = test_6_checks(print);
            REQUIRE(check == true); // bridge speed is used.
        }

        WHEN("support_material_contact_distance = 0 & raft_layers = 5") {
            print.default_object_config.support_material_contact_distance = 0;
            print.default_object_config.raft_layers = 5;
            print.add_model_object(model.objects[0]);

            bool check = test_6_checks(print);

            REQUIRE(check == true); // bridge speed is not used.
        }
    }
}

#endif
