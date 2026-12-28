#include <catch2/catch.hpp>

#include "libslic3r/Exception.hpp"
#include "libslic3r/FDM/FlushReceiver/GCodeState.hpp"
#include "libslic3r/GCode/SmoothSpeedAndAcc.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <cmath>
#include <limits>
#include <string>

using namespace Slic3r;
using namespace Slic3r::FlushReceiver;

TEST_CASE("Receiver state credits only the currently selected target tool",
          "[FlushReceiver][GCodeState]")
{
    const auto state = flush_receiver_template_state(
        "M83\n; FLUSH_START\nG1 E99\n"
        "T1\nG1 E2\nT0\nG1 E50\nT1\nG1 E3\nT0\n; FLUSH_END\n",
        Vec3d::Zero(), Vec2d::Zero(), 1, true, 0., gcfKlipper);

    CHECK(state.target_toolchange_count == 2);
    CHECK(state.foreign_toolchange_count == 2);
    CHECK_FALSE(state.saw_target_tool);
    CHECK(state.outside_filament == Approx(5.));
    CHECK(state.outside_motion_filament == Approx(0.));
}

TEST_CASE("Receiver state tracks absolute and relative motion with the incoming XY offset",
          "[FlushReceiver][GCodeState]")
{
    const auto state = flush_receiver_template_state(
        "T1\nM82\nG90\n; FLUSH_START\nG1 X4 Y5 Z1 E12 F1800\n"
        "G91\nM83\nG1 X2 Y-3 Z0.5 E4\n"
        "G90\nM82\nG92 E7\nG1 X3 Y4 Z2 E9\n; FLUSH_END\n",
        Vec3d(10., 20., 0.5), Vec2d(2., 3.), 1, false, 10., gcfKlipper);

    CHECK(state.position.x() == Approx(5.));
    CHECK(state.position.y() == Approx(7.));
    CHECK(state.position.z() == Approx(2.));
    CHECK_FALSE(state.relative_xyz);
    CHECK_FALSE(state.relative_e);
    CHECK(state.e_position == Approx(9.));
    CHECK(state.feedrate_mm_min == Approx(1800.));
    CHECK(state.outside_filament == Approx(8.));
    CHECK(state.outside_motion_filament == Approx(8.));
}

TEST_CASE("Marlin addressing commands clear the E override while Klipper retains it",
          "[FlushReceiver][GCodeState]")
{
    struct Example {
        GCodeFlavor flavor;
        const char* modes;
        bool relative_xyz;
        bool relative_e;
        double deposited;
    };
    const Example examples[] = {
        {gcfMarlinLegacy,   "M83\nG90", false, false, 2.},
        {gcfMarlinFirmware, "M83\nG90", false, false, 2.},
        {gcfKlipper,        "M83\nG90", false, true,  4.},
        {gcfMarlinLegacy,   "M82\nG91", true,  true,  4.},
        {gcfMarlinFirmware, "M82\nG91", true,  true,  4.},
        {gcfKlipper,        "M82\nG91", true,  false, 2.},
    };
    for (const auto& example : examples) {
        INFO("flavor " << int(example.flavor) << ", modes:\n" << example.modes);
        const auto state = flush_receiver_template_state(
            std::string("T1\n") + example.modes +
                "\n; FLUSH_START\nG1 E2\nG1 E2\n; FLUSH_END\n",
            Vec3d::Zero(), Vec2d::Zero(), 1, false, 0., example.flavor);

        CHECK(state.relative_xyz == example.relative_xyz);
        CHECK(state.relative_e == example.relative_e);
        CHECK(state.e_position == Approx(example.deposited));
        CHECK(state.outside_filament == Approx(example.deposited));
    }
}

TEST_CASE("Receiver recovery repays initial and incoming tool retraction before deposition",
          "[FlushReceiver][GCodeState]")
{
    const auto state = flush_receiver_template_state(
        "M83\n; FLUSH_START\nG1 E2\nG1 E3\nG1 E-4\nG1 E3\n"
        "T1\nG1 E3\nG1 E-1\n; FLUSH_END\n",
        Vec3d::Zero(), Vec2d::Zero(), 1, true, 0., gcfKlipper,
        FlushReceiverTemplateContext::Initialization, 3., 2.);

    CHECK(state.retracted == Approx(1.));
    CHECK(state.outside_filament == Approx(3.));
    CHECK(state.outside_motion_filament == Approx(0.));
    CHECK(state.e_position == Approx(6.));
    CHECK(state.target_toolchange_count == 1);
}

TEST_CASE("Receiver motion receipts require marked XY deposition including full circle arcs",
          "[FlushReceiver][GCodeState]")
{
    const auto state = flush_receiver_template_state(
        "T1\nM83\nG1 X10 E100 ; FLUSH_START\n"
        "; FLUSH_START\nG1 E2\nG1 Z2 E3\nG1 X20 E4\n"
        "G2 I5 E5\nG3 J-5 E6\n; FLUSH_END\nG1 X30 E8\n",
        Vec3d::Zero(), Vec2d::Zero(), 1, true, 0., gcfKlipper);

    CHECK(state.outside_filament == Approx(20.));
    CHECK(state.outside_motion_filament == Approx(15.));
    CHECK(state.position.x() == Approx(30.));
    CHECK(state.position.z() == Approx(2.));
}

TEST_CASE("Receiver initialization knows its target without a T but rejects unknown XYZ resets",
          "[FlushReceiver][GCodeState]")
{
    const auto state = flush_receiver_template_state(
        "M83\n; FLUSH_START\nG1 X5 Y6 Z1 E4 F300\n; FLUSH_END\n",
        Vec3d::Zero(), Vec2d::Zero(), 1, true, 0., gcfKlipper,
        FlushReceiverTemplateContext::Initialization);

    CHECK(state.saw_target_tool);
    CHECK(state.target_toolchange_count == 0);
    CHECK(state.foreign_toolchange_count == 0);
    CHECK(state.outside_filament == Approx(4.));
    CHECK(state.outside_motion_filament == Approx(4.));
    CHECK(state.position.x() == Approx(5.));
    CHECK(state.position.y() == Approx(6.));
    CHECK(state.position.z() == Approx(1.));

    for (const char* gcode : {"G92 X0\n", "G92 Y0\n", "G92 Z0\n"}) {
        INFO("initialization reset: " << gcode);
        CHECK_THROWS_MATCHES(
            flush_receiver_template_state(
                gcode, Vec3d::Zero(), Vec2d::Zero(), 1, true, 0., gcfKlipper,
                FlushReceiverTemplateContext::Initialization),
            SlicingError,
            Catch::Matchers::Message("Flush receiver initialization cannot reset unknown XYZ coordinates."));
    }
}

TEST_CASE("Receiver state rejects unbalanced expanded flush markers with the existing errors",
          "[FlushReceiver][GCodeState]")
{
    struct Example { const char* gcode; const char* message; };
    const Example examples[] = {
        {"; FLUSH_START\n; FLUSH_START\n; FLUSH_END\n; FLUSH_END\n",
         "Expanded flush receiver template contains nested FLUSH_START markers."},
        {"; FLUSH_END\n",
         "Expanded flush receiver template contains FLUSH_END without FLUSH_START."},
        {"; FLUSH_START\nG1 E4\n",
         "Expanded flush receiver template leaves FLUSH_START without FLUSH_END."},
    };
    for (const auto& example : examples) {
        INFO("expanded template:\n" << example.gcode);
        CHECK_THROWS_MATCHES(
            flush_receiver_template_state(
                example.gcode, Vec3d::Zero(), Vec2d::Zero(), 1, true, 0., gcfKlipper),
            SlicingError, Catch::Matchers::Message(example.message));
    }
}

TEST_CASE("Receiver state rejects untracked firmware effects with the existing errors",
          "[FlushReceiver][GCodeState]")
{
    struct Example { const char* gcode; const char* message; };
    const Example examples[] = {
        {"PURGE_FILAMENT\n",
         "Flush receiver template invokes an unsupported named firmware macro."},
        {"M92 E400\n",
         "Flush receiver template changes motor, extrusion calibration or coordinate state."},
        {"G92 X0\n",
         "Flush receiver template leaves an unsupported coordinate offset."},
    };
    for (const auto& example : examples) {
        INFO("expanded template:\n" << example.gcode);
        CHECK_THROWS_MATCHES(
            flush_receiver_template_state(
                example.gcode, Vec3d(10., 20., 1.), Vec2d::Zero(), 1, true, 0., gcfKlipper),
            SlicingError, Catch::Matchers::Message(example.message));
    }
}

TEST_CASE("Generated G1 moves and script moves give exactly the same receiver state",
          "[FlushReceiver][GCodeState]")
{
    const auto audit = [](const std::string& moves) {
        return flush_receiver_template_state(
            moves, Vec3d(10., 20., 0.5), Vec2d(2., 3.), 1, false, 10., gcfKlipper);
    };
    const std::string moves =
        "T1\n; FLUSH_START\nG1 X190.351 Y93.786 F12800\n"
        "G1 X190.351 Y93.786 E10.03508\nG1 X190.352 Y93.792 E10.11237 ; FLUSH_END\n"
        "G91\nM83\nG1 X-0.012 Y0.123 E-0.02345\nG1 X0 Y0 E0.02543\n"
        "G1 X-0.128 Y0.003 E0.02989\nT0\nG1 X1 Y2 E3\n; FLUSH_END\nG1 X3 Y4 E-0.00001";
    std::string script = moves;
    for (char& c : script)
        if (c == 'G')
            c = 'g';
    const auto generated = audit(moves);
    const auto reference = audit(script);
    CHECK(generated.position.x() == reference.position.x());
    CHECK(generated.position.y() == reference.position.y());
    CHECK(generated.position.z() == reference.position.z());
    CHECK(generated.feedrate_mm_min == reference.feedrate_mm_min);
    CHECK(generated.e_position == reference.e_position);
    CHECK(generated.retracted == reference.retracted);
    CHECK(generated.outside_filament == reference.outside_filament);
    CHECK(generated.outside_motion_filament == reference.outside_motion_filament);
    CHECK(generated.saw_target_tool == reference.saw_target_tool);
}

TEST_CASE("Bounded receiver fragments match explicit target and marker scripts",
          "[FlushReceiver][GCodeState]")
{
    using Context = FlushReceiverTemplateContext;
    for (auto context : {Context::ToolChange, Context::Initialization}) {
        for (const std::string body : {
            "", "   \t", "G1 E1\n",
            "G0 X1.125 Y1.625 F2100 ; FLUSH_END\r\nG1 E0.5\r\n"
            "G2 I-5.125 E1.375 F1200  \r\nG3 J2.375  E0.0625\t; E900\r\n"
            "G1 X3.75\tY0.125 E1.25 ; FLUSH_START\n",
            "G91\nM83\nG1 X2 E-2\nG1 Y1 E3\nT0\nG2 I2 E9\nT1\nG3 J-1 E2\n",
            "G0 X1 X2 E0.25\nG2 I5 E1e3\nG3 J-1 E2 E4\n",
            "\t; FLUSH_END\nG1 X1 E8\n ; FLUSH_START \nG1 Y1 E1\n"}) {
            CAPTURE(int(context), body);
            // Lowercase commands force the general script scanner for comparison.
            std::string script = body;
            for (char& c : script)
                if (c == 'G') c = 'g';
            const std::string prefix = context == Context::ToolChange ? "T1\n" : "";
            const auto a = flush_receiver_template_state(
                prefix + "; FLUSH_START\n" + script + "; FLUSH_END\n",
                Vec3d(2., 3., 0.2), Vec2d(1., -2.), 1, true, 0.125, gcfKlipper, context, 0.75);
            const std::string source = "T0\n" + body + "M92 E5\n";
            const auto b = flush_receiver_generated_state(
                std::string_view(source).substr(3, body.size()),
                Vec3d(2., 3., 0.2), Vec2d(1., -2.), 1, true, 0.125, gcfKlipper, context, 0.75);
            CHECK(a.position == b.position);
            CHECK(a.relative_xyz == b.relative_xyz);
            CHECK(a.relative_e == b.relative_e);
            CHECK(a.e_position == b.e_position);
            CHECK(a.retracted == b.retracted);
            CHECK(a.outside_filament == b.outside_filament);
            CHECK(a.outside_motion_filament == b.outside_motion_filament);
            CHECK(a.saw_target_tool == b.saw_target_tool);
            CHECK(a.target_toolchange_count == b.target_toolchange_count);
            CHECK(a.foreign_toolchange_count == b.foreign_toolchange_count);
            if (std::isnan(a.feedrate_mm_min))
                CHECK(std::isnan(b.feedrate_mm_min));
            else
                CHECK(a.feedrate_mm_min == b.feedrate_mm_min);
        }
    }
}

TEST_CASE("Receiver fragment errors preserve script and marker semantics",
          "[FlushReceiver][GCodeState]")
{
    const auto audit = [](std::string_view body) {
        return flush_receiver_generated_state(body, Vec3d::Zero(), Vec2d::Zero(), 1, true, 0., gcfKlipper,
                                              FlushReceiverTemplateContext::Initialization);
    };
    CHECK_THROWS_WITH(audit("G1 X0.5 E1"), "Expanded flush receiver template leaves FLUSH_START without FLUSH_END.");
    CHECK_THROWS_WITH(audit("\t; FLUSH_START\r\n"), "Expanded flush receiver template contains nested FLUSH_START markers.");
    CHECK_THROWS_WITH(audit("; FLUSH_END\n"), "Expanded flush receiver template contains FLUSH_END without FLUSH_START.");
    CHECK_THROWS_WITH(audit("G92 X1\n"), "Flush receiver initialization cannot reset unknown XYZ coordinates.");
    CHECK_THROWS_WITH(audit("G2.0 I1 E3\n"), "Flush receiver template uses an unsupported decimal G command.");
    CHECK_THROWS_WITH(audit("G3 J1 E0.25 Einf\n"), "Flush receiver template contains a nonfinite extrusion coordinate.");
    CHECK_THROWS_WITH(audit("G1 X1 E2\nM92 E5\n"),
                      "Flush receiver template changes motor, extrusion calibration or coordinate state.");
}

TEST_CASE("Noncanonical G1 script moves retain legacy axis and error handling",
          "[FlushReceiver][GCodeState]")
{
    const auto audit = [](const std::string& move) {
        return flush_receiver_template_state(
            "T1\n; FLUSH_START\n" + move + "\n; FLUSH_END\n",
            Vec3d::Zero(), Vec2d::Zero(), 1, true, 0., gcfKlipper);
    };
    const auto state = audit("G1 X1 Y2 E0.12 E0.25 Z3 F900 ; E999");
    CHECK(state.outside_motion_filament == 0.25);
    CHECK(state.position.z() == 3.);
    CHECK(state.feedrate_mm_min == 900.);
    CHECK_THROWS_AS(audit("G1 X1 Y2 E0.12 Einf"), SlicingError);
    // The script scanner treats the final exponent 'e' as another E word.
    CHECK(audit("G1 X1 Y2 E1e3").e_position == 3.);
    CHECK_THROWS_AS(audit("G1.0 X1 Y2 E0.12"), SlicingError);
}

TEST_CASE("Idle replay bounds mass limits through temporary peaks and repeated rebases",
          "[FlushReceiver][IdlePurgeReplay]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("acceleration_limit_mess_enable", new ConfigOptionBool(true));
    config.set_key_value("acceleration_limit_mess", new ConfigOptionString("[[1,1.2,80,1000]]"));
    config.set_key_value("speed_limit_to_height_enable", new ConfigOptionBool(false));
    SmoothSpeedAcc saved, live;
    saved.init_limit(config);
    live.init_limit(config);
    const auto start = saved.replay_state();
    double speed = 300., acc = 10000.;
    saved.detect_speed(speed, 999.5, 1.);
    saved.detect_acc(acc, 800., 1.);
    auto end = saved.replay_state();
    CHECK(end.peak_weight_g == 999.5);
    // The limit parser scales the first boundary of this profile to 1000.5 g.
    CHECK(live.can_replay(start, end, 0.5));
    CHECK_FALSE(live.can_replay(start, end, 1.));
    live.restore_replay(end, 0.5);
    CHECK(live.replay_state().peak_weight_g == 1000.);
    end.rebase_peak(0., 0.5);
    CHECK_FALSE(live.can_replay(start, end, 0.5));

    saved.detect_acc(acc, 1100., 1.);
    saved.detect_speed_min(speed, 700., 1.);
    CHECK(live.can_replay(start, saved.replay_state(), 0.));
    CHECK_FALSE(live.can_replay(start, saved.replay_state(), 0.01));
    CHECK_FALSE(live.can_replay(start, end, std::numeric_limits<double>::infinity()));
}

TEST_CASE("Idle replay checks and restores the running minima of height limits",
          "[FlushReceiver][IdlePurgeReplay]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("acceleration_limit_mess_enable", new ConfigOptionBool(false));
    config.set_key_value("speed_limit_to_height_enable", new ConfigOptionBool(true));
    config.set_key_value("speed_limit_to_height", new ConfigOptionString("[[1,2,5,50]]"));
    config.set_key_value("outer_wall_speed", new ConfigOptionFloatsNullable{200.});
    config.set_key_value("default_acceleration", new ConfigOptionFloatsNullable{5000.});
    SmoothSpeedAcc saved, live;
    saved.init_limit(config);
    live.init_limit(config);
    const auto start = saved.replay_state();
    double speed = 10000., acc = 100000.;
    saved.detect_speed(speed, 0., 1.5);
    saved.detect_acc(acc, 0., 1.5);
    REQUIRE(speed < 10000.);
    REQUIRE(acc < 100000.);
    const auto end = saved.replay_state();
    CHECK(live.can_replay(start, end, 0.));
    live.restore_replay(end, 0.);
    CHECK_FALSE(live.can_replay(start, end, 0.));
    double next_speed = 10000., next_acc = 100000.;
    live.detect_speed(next_speed, 0., 3.);
    live.detect_acc(next_acc, 0., 3.);
    CHECK(next_speed == speed);
    CHECK(next_acc == acc);
}

TEST_CASE("Native support audits share only identical member motion and starting state",
          "[FlushReceiver][GCodeState]")
{
    NativeSupportMotionAudit audit;
    const std::string text = "G1 X2 Y2 E5\n";
    auto read = [&](std::string_view fragment, double debt = 1., double e = 2., bool relative = false,
                    unsigned tool = 0, double x = 1., double offset = 0., GCodeFlavor flavor = gcfKlipper) {
        return audit.inspect(fragment, Vec3d(x, 2., .4), Vec2d(offset, 0.), tool, relative, e, flavor, debt);
    };
    CHECK(read(text).outside_motion_filament == Approx(2.));
    CHECK(read(std::string(text)).outside_motion_filament == Approx(2.));
    CHECK(audit.hits() == 1);
    CHECK(read(text, 3.).outside_motion_filament == 0.);
    CHECK(read(text, 3., 1.).outside_motion_filament == Approx(1.));
    CHECK(read(text, 3., 1., true).outside_motion_filament == Approx(2.));
    CHECK(read(text, 3., 1., true, 1).outside_motion_filament == Approx(2.));
    CHECK(read(text, 3., 1., true, 1, 2.).outside_motion_filament == 0.);
    CHECK(read(text, 3., 1., true, 1, 2., 1.).outside_motion_filament == Approx(2.));
    CHECK(read(text, 3., 1., true, 1, 2., 1., gcfMarlinLegacy).outside_motion_filament == Approx(2.));
    CHECK(audit.hits() == 1);
    CHECK(read(text).outside_motion_filament == Approx(2.));
    CHECK(read("G1 X1 Y2 E5\n").outside_motion_filament == 0.);
    CHECK_THROWS_AS(read("; FLUSH_END\n"), SlicingError);
    CHECK(read(text).outside_motion_filament == Approx(2.));
    audit.invalidate();
    CHECK(read(text).outside_motion_filament == Approx(2.));
    const std::string large = ";" + std::string(65536, ' ') + "\n" + text;
    CHECK(read(large).outside_motion_filament == Approx(2.));
    CHECK(read(large).outside_motion_filament == Approx(2.));
    CHECK(audit.hits() == 1);
}
