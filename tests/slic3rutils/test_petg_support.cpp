#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/SupportFilamentWarnings.hpp"

using namespace Slic3r;

TEST_CASE("PETG support warning follows the effective object settings", "[19014]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(2);
    config.set_deserialize_strict("filament_colour", "#FFFFFF;#000000");
    config.set_deserialize_strict("filament_diameter", "1.75,1.75");
    config.set_deserialize_strict("filament_map_mode", "Manual");
    config.set_deserialize_strict("filament_map", "1,1");
    config.set_deserialize_strict("filament_map_2", "0,0");
    config.option<ConfigOptionStrings>("filament_type")->values = {"PLA", "PETG"};
    config.option<ConfigOptionBools>("filament_is_support")->values = {false, false};
    config.set_deserialize_strict("enable_support", "1");

    Model model;
    ModelObject *object = model.add_object();
    object->add_volume(make_cube(10., 10., 10.))->config.set_key_value("extruder", new ConfigOptionInt(1));
    object->add_instance();
    Print print;
    auto warns = [&] {
        print.apply(model, config);
        return GUI::uses_petg_for_support(print);
    };

    CHECK_FALSE(warns());
    config.set_deserialize_strict("support_filament", "2");
    CHECK(warns());
    object->config.set_key_value("support_filament", new ConfigOptionInt(1));
    CHECK_FALSE(warns());
    object->config.set_key_value("support_interface_filament", new ConfigOptionInt(2));
    CHECK(warns());
    config.set_deserialize_strict("enable_support", "0");
    CHECK_FALSE(warns());
    config.set_deserialize_strict("raft_layers", "2");
    CHECK(warns());
    config.option<ConfigOptionBools>("filament_is_support")->values[1] = true;
    CHECK_FALSE(warns());
    CHECK_FALSE(GUI::is_regular_petg(config, 0));
    CHECK_FALSE(GUI::is_regular_petg(config, 3));
}
