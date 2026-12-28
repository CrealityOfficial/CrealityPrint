#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/CustomFanControl.hpp"
#include "libslic3r/GCode/PathologicalSegmentAccelFilter.hpp"

#include <boost/filesystem.hpp>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace Slic3r;


TEST_CASE("Startup filament selection accepts LF and CRLF", "[GCodeProcessor][StartupFilament]")
{
    const std::string eol = GENERATE("\n", "\r\n");
    CHECK(GCodeProcessor::get_gcode_last_filament("T0" + eol + "G90" + eol + "T2 " + eol) == 2);
    CHECK(GCodeProcessor::get_gcode_last_filament("; T3" + eol + "T0" + eol) == 0);
    CHECK(GCodeProcessor::get_gcode_last_filament("; T3" + eol + "G90" + eol) == -1);
}

TEST_CASE("In-tower lift start ignores coordinates in G-code comments", "[GCodeProcessor][PositionComments]")
{
    const std::string eol = GENERATE("\n", "\r\n");
    Vec3f pos(10.f, 20.f, 0.2f);
    const std::string comments = "; G0 X99 Y98 Z97" + eol + "G1 F30000 ; Z100 X99 Y98" + eol;
    CHECK_FALSE(GCodeProcessor::get_in_tower_lift_start(comments, pos));
    CHECK(pos == Vec3f(10.f, 20.f, 0.2f));

    // Keep short moves even when stripping the comment leaves only five characters.
    const std::string moves = "G0 X1; Y99 Z98" + eol + "G1 Z1 ; X97" + eol +
                              "G2 Y2 I1 J0 ; Z96" + eol + "G3 I1 J0; X95 Y94 Z93" + eol;
    REQUIRE(GCodeProcessor::get_in_tower_lift_start(moves, pos));
    CHECK(pos == Vec3f(1.f, 2.f, 1.f));
}

TEST_CASE("Only in-tower lift planning opts into short moves and long coordinates", "[GCodeProcessor][PositionComments]")
{
    const std::string moves = "G1 X1\nG1 Z0\nG1 Y123.45678\nG1 Z12.345678\n";
    Vec3f pos(10.f, 20.f, 0.2f);
    double z = 0.2;
    CHECK_FALSE(GCodeProcessor::get_last_position_from_gcode(moves, pos));
    CHECK_FALSE(GCodeProcessor::get_last_z_from_gcode(moves, z));
    CHECK(pos == Vec3f(10.f, 20.f, 0.2f));
    CHECK(z == Approx(0.2));

    REQUIRE(GCodeProcessor::get_in_tower_lift_start(moves, pos));
    CHECK(pos.x() == Approx(1.));
    CHECK(pos.y() == Approx(123.45678));
    CHECK(pos.z() == Approx(12.345678));
}

TEST_CASE("Klipper solved junctions match the full trapezoid calculation", "[GCodeProcessor][TimeFlush]")
{
    const float speed2 = 1234.5f;
    const float below = std::nextafter(speed2, 0.f);
    const struct { float start, cruise, end, distance; } cases[] = {
        {0.f, speed2, 0.f, 0.01f},
        {speed2, speed2, speed2, 0.01f},
        {below, speed2, speed2, 2.f},
        {speed2, speed2, below, 2.f},
        {0.f, speed2, speed2, 2.f},
        {speed2, speed2, 0.f, 2.f},
        {0.f, 0.f, 0.f, 1.f}
    };
    GCodeProcessor::TimeBlock actual;
    for (const auto& c : cases) {
        CAPTURE(c.start, c.cruise, c.end, c.distance);
        GCodeProcessor::TimeBlock expected;
        actual.common.distance = expected.common.distance = c.distance;
        actual.common.acceleration = expected.common.acceleration = 1000.f;
        expected.feedrate_profile.entry = std::sqrt(c.start);
        expected.feedrate_profile.cruise = std::sqrt(c.cruise);
        expected.feedrate_profile.exit = std::sqrt(c.end);
        expected.calculate_trapezoid();
        actual.set_junction(c.start, c.cruise, c.end);
        CHECK(actual.feedrate_profile.entry == expected.feedrate_profile.entry);
        CHECK(actual.feedrate_profile.exit == expected.feedrate_profile.exit);
        CHECK(actual.trapezoid.cruise_feedrate == expected.trapezoid.cruise_feedrate);
        CHECK(actual.trapezoid.accelerate_until == expected.trapezoid.accelerate_until);
        CHECK(actual.trapezoid.decelerate_after == expected.trapezoid.decelerate_after);
        CHECK(actual.time() == expected.time());
    }
}

TEST_CASE("Timed motion spans preserve lookahead and motion IDs after capacity planning", "[GCodeProcessor][TimeFlush]")
{
    PrintConfig config;
    config.gcode_flavor.value = GENERATE(gcfKlipper, gcfMarlinFirmware);
    GCodeProcessor control, planned;
    const std::string prefix = "G90\nM83\nG1 Z0.2 F1800\n";
    for (auto* processor : {&control, &planned}) {
        processor->apply_config(config);
        processor->initialize("timing.gcode");
        processor->process_buffer(prefix);
    }
    planned.reserve_additional_moves(8192);
    std::string moves = "G91\nG1 F6000\n";
    for (int i = 0; i < 4120; ++i)
        moves += "G1 X0.2 E0.01\n";
    double feedrate = 0.;
    control.process_buffer(moves);
    planned.process_time_flush_moves(moves, 0, moves.size(), feedrate);
    CHECK(feedrate == 6000.);
    const auto mode = PrintEstimatedStatistics::ETimeMode::Normal;
    const auto committed = planned.get_time(mode);
    const double observed = planned.time_at_tower_change();
    CHECK(observed == control.time_at_tower_change());
    CHECK(observed > 8.);
    if (config.gcode_flavor.value == gcfKlipper)
        CHECK(planned.get_time(mode) == committed);
    CHECK(planned.time_at_tower_change() == observed);
    const std::string suffix = "G1 E-0.5 F1200\nG1 Y1 Z0.1 F600\nG1 E0.5\nM400\n";
    control.process_buffer(suffix);
    planned.process_buffer(suffix);
    CHECK(planned.get_time(mode) == control.get_time(mode));
    REQUIRE(planned.result().moves.size() == control.result().moves.size());
    CHECK(planned.result().object_id_by_move_id == control.result().object_id_by_move_id);
    CHECK(planned.result().moves.back().gcode_id == control.result().moves.back().gcode_id);
    GCodeReader reader;
    reader.parse_buffer(prefix + moves + suffix, [&](GCodeReader&, const GCodeReader::GCodeLine& line) {
        planned.record_written_line(line.raw());
    });
    REQUIRE_THROWS_WITH(planned.record_written_line("G1 X1\n"),
                        "G-code motion mapping has more written commands than parsed commands.\n");
}

TEST_CASE("Timed flush motion spans preserve processing and raw feedrate", "[GCodeProcessor][TimeFlush]")
{
    const std::string prefix = "G90\nM83\n";
    std::string moves;
    double expected_feedrate = 600.;
    SECTION("bounded CRLF span excludes following commands") {
        moves = "G1 X5 E1 F1200\r\nG1 X10 E1\r\nG0 Y5 F1800\r\n";
        expected_feedrate = 1800.;
    }
    SECTION("last line without newline") {
        moves = "G1 X5 E1 F1200\nG1 X10 E1 F900";
        expected_feedrate = 900.;
    }
    SECTION("no feedrate keeps the entry value and ignores comments") {
        moves = "G1 X5 E1 ; F9999\nG1 X10 E1\n";
    }
    std::string expected_fan;
    SECTION("isolated carriage returns still separate motion and fan commands") {
        moves = "G1 X1 F600\rM106 S150\rM204 F500\n";
        expected_fan = "M106 S150\n";
    }
    SECTION("mixed commands share the motion parser and keep the model fan") {
        moves = "G1 X5 E1 F1200\r\n; F9999\r\nM106 P0 S127\r\nM204 F500\r\nG1 X10 E1\r\nM106 P2 S144\r\n";
        expected_feedrate = 1200.;
        expected_fan = "M106 P0 S127\n";
    }
    SECTION("arc feedrate is observed") {
        moves = "G1 X5 Y0 F1200\nG2 X10 Y5 I5 J0 E1 F900\nG3 X15 Y0 I5 J0 E1 F700\n";
        expected_feedrate = 700.;
    }
    const std::string suffix = moves.back() == '\n' ? "M106 S128\nG1 F9999\n" : "";
    const std::string source = prefix + moves + suffix;
    GCodeProcessor original, shared;
    PrintConfig config;
    original.apply_config(config);
    shared.apply_config(config);
    original.process_buffer(prefix);
    shared.process_buffer(prefix);
    original.process_buffer(moves);
    double feedrate = 600.;
    CustomFanControlTracker fan;
    shared.process_time_flush_moves(source, prefix.size(), prefix.size() + moves.size(), feedrate, &fan, gcfMarlinLegacy);
    CHECK(fan.restore_after({}, gcfMarlinLegacy) == expected_fan);
    CHECK(feedrate == Approx(expected_feedrate));
    const auto before = original.time_flush_snapshot();
    const auto after = shared.time_flush_snapshot();
    for (size_t axis = 0; axis < 4; ++axis)
        CHECK(after.coordinate[axis] == Approx(before.coordinate[axis]));
    CHECK(after.absolute_xyz == before.absolute_xyz);
    CHECK(after.absolute_e == before.absolute_e);
    original.layer_time();
    shared.layer_time();
    CHECK(shared.get_time(PrintEstimatedStatistics::ETimeMode::Normal) ==
          Approx(original.get_time(PrintEstimatedStatistics::ETimeMode::Normal)));
    GCodeReader reader;
    reader.parse_buffer(moves, [&](GCodeReader&, const GCodeReader::GCodeLine& line) {
        CHECK_NOTHROW(shared.record_written_line(line.raw()));
    });
}

TEST_CASE("Klipper flush statistics attribute only net feed to each filament", "[GCodeProcessor][FlushVolume]")
{
    const double area = PI * 0.875 * 0.875;
    PrintConfig config;
    config.gcode_flavor.value = gcfKlipper;
    config.filament_diameter.values = {1.75, 1.75};
    config.nozzle_volume.values = {6.0 * area};

    GCodeProcessor processor;
    processor.apply_config(config);
    processor.initialize("flush.gcode");
    processor.process_buffer("G90\nM83\nT1\nG1 X5 E1 F600\nT0\n; flush_volumes_matrix = 0,100,100,0\n");

    double old_mm = 0.0;
    double new_mm = 0.0;
    SECTION("equal feed and retract do not trigger the matrix fallback") {
        processor.process_buffer("; FLUSH_START\nG1 E14 F600\nG1 E-14\n; FLUSH_END\n");
    }
    SECTION("partial retract removes the new filament first") {
        processor.process_buffer("; FLUSH_START\nG1 E14 F600\nG1 E-4\n; FLUSH_END\n");
        old_mm = 6.0;
        new_mm = 4.0;
    }
    SECTION("leading retract is recovered before charging either filament, including at EOF") {
        processor.process_buffer("; FLUSH_START\nG1 E-4 F600\nG1 E8\n");
        old_mm = 4.0;
    }
    SECTION("an excess retract does not consume another flush window's volume or nozzle contents") {
        processor.process_buffer("; FLUSH_START\nG1 E4 F600\n; FLUSH_END\n"
                                 "; FLUSH_START\nG1 E-8\n; FLUSH_END\n"
                                 "; FLUSH_START\nG1 E6\n; FLUSH_END\n");
        old_mm = 6.0;
        new_mm = 4.0;
    }
    SECTION("a tool change inside the markers closes the old tool's accounting") {
        processor.process_buffer("; FLUSH_START\nG1 E10 F600\nT1\nG1 E-10\n; FLUSH_END\n");
        old_mm = 6.0;
        new_mm = 4.0;
    }
    SECTION("without measured flush moves the matrix fallback is preserved") {
        new_mm = 100.0 / area;
    }

    processor.finalize(false);
    const auto& stats = processor.result().print_statistics;
    const auto volume = [](const auto& volumes, size_t tool) {
        const auto it = volumes.find(tool);
        return it == volumes.end() ? 0.0 : it->second;
    };
    CHECK(volume(stats.flush_per_filament, 0) == Approx(new_mm * area).margin(1e-5));
    CHECK(volume(stats.flush_per_filament, 1) == Approx(old_mm * area).margin(1e-5));
    CHECK(volume(stats.total_volumes_per_extruder, 0) == Approx(new_mm * area).margin(1e-5));
    CHECK(volume(stats.total_volumes_per_extruder, 1) == Approx((old_mm + 1.0) * area).margin(1e-5));
}

TEST_CASE("G-code written motion validation follows parsed command order", "[GCodeProcessor][PostProcess]")
{
    GCodeProcessor processor;
    const std::string first_line = "G1 X1 F600\n";
    const std::string second_line = "G1 X2\n";

    processor.process_buffer(first_line + second_line);
    CHECK_NOTHROW(processor.record_written_line(first_line));
    CHECK_NOTHROW(processor.record_written_line(second_line));
}

TEST_CASE("G-code written motion validation rejects unparsed commands", "[GCodeProcessor][PostProcess]")
{
    GCodeProcessor processor;
    REQUIRE_THROWS_WITH(
        processor.record_written_line("G1 X1\n"),
        "G-code motion mapping has more written commands than parsed commands.\n");
}

namespace {
struct ExcludeObjectGCodeFile {
    boost::filesystem::path path = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("exclude-object-%%%%-%%%%.gcode");

    ~ExcludeObjectGCodeFile()
    {
        boost::system::error_code ec;
        boost::filesystem::remove(path, ec);
        boost::filesystem::remove(path.string() + ".postprocess", ec);
    }

    void write(const std::string& gcode) const
    {
        std::ofstream out(path.string(), std::ios::binary);
        out.write(gcode.data(), static_cast<std::streamsize>(gcode.size()));
        REQUIRE(out.good());
    }

    std::string read() const
    {
        std::ifstream in(path.string(), std::ios::binary);
        REQUIRE(in.good());
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
};

ExcludeObjectEndInfo exclude_object_info(int id, const std::string& name)
{
    ExcludeObjectEndInfo info;
    info.id = id;
    info.name = name;
    info.end_pos = Vec3d(1.25, 2.5, 3.75);
    info.has_end_pos = true;
    return info;
}
}

TEST_CASE("Exclude-object directory uses final optimized output offsets", "[GCodeProcessor][PostProcess][ExcludeObject]")
{
    const std::string end_line = "EXCLUDE_OBJECT_END NAME=part\n";
    const std::string missing_pos_line = "EXCLUDE_OBJECT_END NAME=missing_pos\n";
    std::string gcode = "; total filament used [g] = 100000.00\n" + end_line;
    bool marker = true;
    SECTION("last END crosses a copy buffer boundary") {
        const size_t padding_size = 256 * 1024 - 12 - end_line.size() - missing_pos_line.size();
        gcode += std::string(padding_size - 1, ';') + "\n";
    }
    SECTION("missing executable marker appends at EOF") { marker = false; }
    gcode += missing_pos_line;
    gcode += end_line;
    if (marker)
        gcode += "; EXECUTABLE_BLOCK_END\n; CONFIG_BLOCK_START\n; retained tail\n";

    ExcludeObjectGCodeFile file;
    file.write(gcode);
    GCodeProcessor processor;
    PrintConfig config;
    config.gcode_flavor.value = gcfKlipper;
    processor.apply_config(config);
    processor.initialize(file.path.string());
    auto missing_pos = exclude_object_info(8, "missing_pos");
    missing_pos.has_end_pos = false;
    processor.set_exclude_object_end_infos({exclude_object_info(7, "part"), missing_pos,
                                           exclude_object_info(9, "missing_end")});
    processor.process_buffer(gcode);
    processor.finalize(true, 0.f, 0.f, false);

    const std::string output = file.read();
    REQUIRE(output.find("100000.00") == std::string::npos);
    const size_t end_pos = output.rfind(end_line);
    REQUIRE(end_pos != std::string::npos);
    const size_t expected_offset = end_pos + end_line.size() - 1;
    const std::string block = "\n; EXCLUDE_OBJECT_ID_BLOCK_START\n"
        "; EXCLUDE_OBJECT_ID ID=7 NAME=part END_OFFSET=" + std::to_string(expected_offset) +
        " END_POS=(1.250,2.500,3.750)\n; EXCLUDE_OBJECT_ID_BLOCK_END\n";
    REQUIRE(output.find(block) != std::string::npos);
    CHECK(output.find("; EXCLUDE_OBJECT_ID ID=8 ") == std::string::npos);
    CHECK(output.find("; EXCLUDE_OBJECT_ID ID=9 ") == std::string::npos);
    CHECK(output.find("; EXCLUDE_OBJECT_ID_BLOCK_START", output.find(block) + block.size()) == std::string::npos);
    if (marker)
        CHECK(output.find("; EXECUTABLE_BLOCK_END\n" + block + "; CONFIG_BLOCK_START\n") != std::string::npos);
    else
        CHECK(output.substr(output.size() - block.size()) == block);
    std::vector<size_t> line_ends;
    for (size_t i = 0; i < output.size(); ++i)
        if (output[i] == '\n')
            line_ends.push_back(i + 1);
    CHECK(processor.result().lines_ends == line_ends);
}

TEST_CASE("Unterminated END retains legacy eligibility and EOF offset", "[GCodeProcessor][PostProcess][ExcludeObject]")
{
    GCodeProcessor processor;
    processor.set_exclude_object_end_infos({exclude_object_info(7, "part")});
    REQUIRE(processor.build_exclude_object_id_block().empty());
    const std::string line = "EXCLUDE_OBJECT_END NAME=part";
    CHECK_FALSE(processor.process_exclude_object_output_line(line, line.size()));
    CHECK(processor.build_exclude_object_id_block().find(
        "NAME=part END_OFFSET=" + std::to_string(line.size()) + " END_POS=") != std::string::npos);
    processor.reset();
    CHECK(processor.build_exclude_object_id_block().empty());
    CHECK_FALSE(processor.process_exclude_object_output_line("; EXECUTABLE_BLOCK_END", 100));
}

TEST_CASE("Protection output callback observes rewritten byte positions", "[GCodeProcessor][PostProcess][ExcludeObject]")
{
    GCodeProcessor processor;
    processor.set_exclude_object_end_infos({exclude_object_info(7, "part")});
    KlipperSim::SimConfig sim_config;
    sim_config.mcu_total = 8;
    sim_config.nozzle_total = 8;
    sim_config.mcu_pool_total = 8;
    sim_config.nozzle_pool_total = 8;
    sim_config.mcu_reserved_slots = 0;
    sim_config.nozzle_reserved_slots = 0;
    PathologicalSegmentAccelFilter filter(true, gcfKlipper, {}, {}, sim_config);
    bool finished = false;
    filter.set_output_callback([&](std::string_view line, std::string& out, bool final) {
        if (final) {
            finished = true;
        } else {
            REQUIRE(!line.empty());
            REQUIRE(line.back() == '\n');
            line.remove_suffix(1);
            if (processor.process_exclude_object_output_line(line, out.size() - 1))
                out += processor.build_exclude_object_id_block();
        }
    });
    std::string gcode = "G90\nM83\nSET_VELOCITY_LIMIT ACCEL=10000 ACCEL_TO_DECEL=5000\n";
    for (int i = 0; i < 100; ++i)
        gcode += i % 2 ? "G1 X0 Y0 E0.01 F12000\n" : "G1 X0.2 Y0.2 E0.01 F12000\n";
    const std::string end_line = "EXCLUDE_OBJECT_END NAME=part\n";
    gcode += end_line + "; EXECUTABLE_BLOCK_END\n; CONFIG_BLOCK_START\n";
    const size_t original_offset = gcode.find(end_line) + end_line.size() - 1;
    const std::string output = filter.process_gcode(std::move(gcode), true);
    REQUIRE(finished);
    const size_t expected_offset = output.find(end_line) + end_line.size() - 1;
    REQUIRE(expected_offset > original_offset);
    CHECK(output.find("NAME=part END_OFFSET=" + std::to_string(expected_offset) + " END_POS=") != std::string::npos);
    CHECK(output.find("; EXECUTABLE_BLOCK_END\n\n; EXCLUDE_OBJECT_ID_BLOCK_START\n") != std::string::npos);
}

TEST_CASE("Arc interpolation belongs only to arc moves across linear runs and seam insertion",
          "[GCodeProcessor][Memory][ArcInterpolation]")
{
    const auto flavor = GENERATE(gcfMarlinFirmware, gcfKlipper);
    CAPTURE(int(flavor));
    PrintConfig config;
    config.gcode_flavor.value = flavor;
    GCodeProcessor processor;
    processor.apply_config(config);
    processor.initialize("arc-memory-regression.gcode");
    processor.set_xy_offset(2., 3.);
    processor.process_buffer("G90\nM83\nG1 X0 Y0 Z0.2 F1200\n"
                             ";TYPE:Outer wall\n;HEIGHT:0.2\n;WIDTH:0.4\n"
                             "G2 X10 Y0 I5 J0 E1 F600\n");
    const auto &result = processor.get_result();
    REQUIRE_FALSE(result.moves.empty());
    const size_t first_arc = result.moves.size() - 1;
    REQUIRE(result.moves[first_arc].move_path_type == EMovePathType::Arc_move_cw);
    const auto first_arc_points = result.moves[first_arc].interpolation_points;
    REQUIRE_FALSE(first_arc_points.empty());

    // Close the outer wall using a long straight run. The next non-extruding
    // arc inserts a Seam before storing that arc, while its scratch data is live.
    std::string straight;
    for (size_t i = 1; i <= 128; ++i)
        straight += "G1 X" + std::to_string(10. - 10. * double(i) / 128.) + " Y0 E0.01\n";
    processor.process_buffer(straight);
    processor.process_buffer("G3 X10 Y0 I5 J0 F600\n");
    const size_t second_arc = result.moves.size() - 1;
    REQUIRE(result.moves[second_arc].move_path_type == EMovePathType::Arc_move_ccw);
    REQUIRE(second_arc > 0);
    REQUIRE(result.moves[second_arc - 1].type == EMoveType::Seam);
    CHECK((result.moves[second_arc - 1].position - Vec3f(2.f, 3.f, 0.2f)).norm() < 1e-5f);

    // Compare with the same public arc parser without a preceding outer loop.
    // Klipper uses periodic Taylor rotations, so its existing interpolation is
    // not an exact analytic circle. Seam insertion must preserve that data.
    GCodeProcessor reference;
    reference.apply_config(config);
    reference.initialize("arc-memory-reference.gcode");
    reference.set_xy_offset(2., 3.);
    reference.process_buffer("G90\nM83\nG1 X0 Y0 Z0.2 F1200\n"
                             ";TYPE:Sparse infill\n;HEIGHT:0.2\n;WIDTH:0.4\n"
                             "G3 X10 Y0 I5 J0 F600\n");
    const auto &reference_moves = reference.get_result().moves;
    REQUIRE_FALSE(reference_moves.empty());
    REQUIRE(reference_moves.back().move_path_type == EMovePathType::Arc_move_ccw);
    const auto &reference_points = reference_moves.back().interpolation_points;
    REQUIRE_FALSE(reference_points.empty());
    for (const auto &move : reference_moves)
        REQUIRE(move.type != EMoveType::Seam);
    REQUIRE(result.moves[second_arc].interpolation_points.size() == reference_points.size());
    for (size_t i = 0; i < reference_points.size(); ++i)
        CHECK((result.moves[second_arc].interpolation_points[i] - reference_points[i]).norm() < 1e-6f);
    processor.process_buffer("G1 X11 Y0 F1200\nG1 E-0.2 F1200\n");

    size_t arcs = 0, straight_extrusions = 0, seams = 0;
    for (size_t i = 0; i < result.moves.size(); ++i) {
        const auto &move = result.moves[i];
        CAPTURE(i, int(move.type), int(move.move_path_type));
        if (move.is_arc_move()) {
            ++arcs;
            REQUIRE_FALSE(move.interpolation_points.empty());
            CHECK((move.position - Vec3f(12.f, 3.f, 0.2f)).norm() < 1e-5f);
            for (const Vec3f &point : move.interpolation_points) {
                CHECK(point.allFinite());
                CHECK(point.z() == Approx(0.2f).margin(1e-5));
            }
        } else {
            CHECK(move.interpolation_points.empty());
            // Empty size with retained per-move arc capacity still wastes memory.
            CHECK(move.interpolation_points.capacity() == 0);
            if (move.type == EMoveType::Seam)
                ++seams;
            if (move.type == EMoveType::Extrude)
                ++straight_extrusions;
        }
    }
    CHECK(arcs == 2);
    CHECK(seams == 1);
    CHECK(straight_extrusions == 128);
    REQUIRE(result.moves[first_arc].interpolation_points.size() == first_arc_points.size());
    for (size_t i = 0; i < first_arc_points.size(); ++i)
        CHECK((result.moves[first_arc].interpolation_points[i] - first_arc_points[i]).norm() < 1e-6f);
}

TEST_CASE("G-code result handoff transfers nested buffers beyond the source lifetime",
          "[GCodeProcessor][Memory][ResultHandoff]")
{
    GCodeProcessorResult target{};
    target.reset();
    target.moves.resize(1);
    {
        GCodeProcessorResult source{};
        source.reset();
        source.filename = "transferred.gcode";
        source.moves.resize(3);
        source.moves[1].move_path_type = EMovePathType::Arc_move_cw;
        source.moves[1].interpolation_points = {Vec3f(1.f, 2.f, 0.2f), Vec3f(2.f, 3.f, 0.2f)};
        source.lines_ends = {12, 24, 36};
        source.custom_interest_by_move_id = {0, 1, 2};
        source.object_id_by_move_id = {4, 4, 5};
        source.tool_change_path = {{1, 2, 3}, {3, 1}};
        source.tool_change_volumes_map = {{1.f, 2.f}, {3.f, 4.f}};
        source.image_data.push_back({{8, 8}, std::vector<unsigned char>(256, 37)});
        const auto *moves = source.moves.data();
        const auto *arc = source.moves[1].interpolation_points.data();
        const auto *lines = source.lines_ends.data();
        const auto *interest = source.custom_interest_by_move_id.data();
        const auto *objects = source.object_id_by_move_id.data();
        const auto *tool_paths = source.tool_change_path.data();
        const auto *tool_path = source.tool_change_path[0].data();
        const auto *volumes = source.tool_change_volumes_map.data();
        const auto *volume = source.tool_change_volumes_map[1].data();
        const auto *images = source.image_data.data();
        const auto *pixels = source.image_data[0].second.data();

        target.take(std::move(source));
        REQUIRE(target.moves.size() == 3);
        REQUIRE(target.tool_change_path.size() == 2);
        REQUIRE(target.tool_change_volumes_map.size() == 2);
        REQUIRE(target.image_data.size() == 1);
        CHECK(target.moves.data() == moves);
        CHECK(target.moves[1].interpolation_points.data() == arc);
        CHECK(target.lines_ends.data() == lines);
        CHECK(target.custom_interest_by_move_id.data() == interest);
        CHECK(target.object_id_by_move_id.data() == objects);
        CHECK(target.tool_change_path.data() == tool_paths);
        CHECK(target.tool_change_path[0].data() == tool_path);
        CHECK(target.tool_change_volumes_map.data() == volumes);
        CHECK(target.tool_change_volumes_map[1].data() == volume);
        CHECK(target.image_data.data() == images);
        CHECK(target.image_data[0].second.data() == pixels);
        REQUIRE_NOTHROW(source.reset());
    }
    CHECK(target.filename == "transferred.gcode");
    REQUIRE(target.moves.size() == 3);
    REQUIRE(target.moves[1].interpolation_points.size() == 2);
    CHECK((target.moves[1].interpolation_points[1] - Vec3f(2.f, 3.f, 0.2f)).norm() < 1e-6f);
    CHECK((target.lines_ends == std::vector<size_t>{12, 24, 36}));
    CHECK((target.custom_interest_by_move_id == std::vector<unsigned char>{0, 1, 2}));
    CHECK((target.object_id_by_move_id == std::vector<int>{4, 4, 5}));
    CHECK((target.tool_change_path[0] == std::vector<int>{1, 2, 3}));
    CHECK((target.tool_change_volumes_map[1] == std::vector<float>{3.f, 4.f}));
    REQUIRE(target.image_data.size() == 1);
    CHECK(target.image_data[0].second == std::vector<unsigned char>(256, 37));
}

TEST_CASE("G-code result handoff retains a completed probe only for the same nonzero session",
          "[GCodeProcessor][Memory][ResultHandoff]")
{
    const uint64_t old_session = GENERATE(uint64_t(0), uint64_t(41));
    const bool same_session = GENERATE(false, true);
    const uint64_t incoming_session = same_session ? old_session : old_session + 1;
    CAPTURE(old_session, incoming_session);
    GCodeProcessorResult target{}, source{};
    target.reset();
    source.reset();
    target.pathological_probe_lifecycle = PathologicalProbeLifecycle::Completed;
    target.pathological_probe_session_id = old_session;
    target.pathological_probe_result.emplace();
    target.pathological_probe_result->status = PathologicalProbeStatus::RiskDetected;
    target.pathological_probe_result->line_idx = 17;
    target.pathological_probe_ticket.emplace();
    target.pathological_probe_ticket->gcode_hash = 111;
    target.pathological_probe_ticket->result = *target.pathological_probe_result;
    source.filename = "incoming.gcode";
    source.pathological_probe_lifecycle = PathologicalProbeLifecycle::Running;
    source.pathological_probe_session_id = incoming_session;
    source.pathological_probe_result.emplace();
    source.pathological_probe_result->status = PathologicalProbeStatus::Safe;
    source.pathological_probe_result->line_idx = 23;
    source.pathological_probe_ticket.emplace();
    source.pathological_probe_ticket->gcode_hash = 222;
    source.pathological_probe_ticket->result = *source.pathological_probe_result;

    target.take(std::move(source));
    source.reset();
    CHECK(target.filename == "incoming.gcode");
    CHECK(target.pathological_probe_session_id == incoming_session);
    REQUIRE(target.pathological_probe_result.has_value());
    REQUIRE(target.pathological_probe_ticket.has_value());
    const bool retained = same_session && old_session != 0;
    CHECK(target.pathological_probe_lifecycle == (retained ?
        PathologicalProbeLifecycle::Completed : PathologicalProbeLifecycle::Running));
    CHECK(target.pathological_probe_result->status == (retained ?
        PathologicalProbeStatus::RiskDetected : PathologicalProbeStatus::Safe));
    CHECK(target.pathological_probe_result->line_idx == (retained ? 17 : 23));
    CHECK(target.pathological_probe_ticket->gcode_hash == (retained ? 111 : 222));
    CHECK(target.pathological_probe_ticket->result.line_idx == (retained ? 17 : 23));
}

TEST_CASE("Bounded generated GCode parsing matches owned substrings", "[GCodeProcessor][TimeFlush]")
{
    const std::string prefix = "G90\nM83\n";
    std::string body = "G1 X5 E1 F1200\r\nM106 S128\r\nG1 X10 E1\n";
    SECTION("no final newline") { body.pop_back(); }
    SECTION("embedded NUL") { body.insert(12, 1, '\0'); }
    const std::string source = prefix + body + (body.back() == '\n' ? "G1 X999\n" : "");
    GCodeProcessor original, bounded;
    PrintConfig config;
    original.apply_config(config);
    bounded.apply_config(config);
    original.process_buffer(prefix);
    bounded.process_buffer(prefix);
    original.process_buffer(body);
    bounded.process_buffer(source, prefix.size(), prefix.size() + body.size());
    const auto a = original.time_flush_snapshot();
    const auto b = bounded.time_flush_snapshot();
    for (size_t i = 0; i < 4; ++i) CHECK(a.coordinate[i] == b.coordinate[i]);
    REQUIRE(original.result().moves.size() == bounded.result().moves.size());
    for (size_t i = 0; i < original.result().moves.size(); ++i) {
        CHECK(original.result().moves[i].position == bounded.result().moves[i].position);
        CHECK(original.result().moves[i].feedrate == bounded.result().moves[i].feedrate);
    }
}

TEST_CASE("Trajectory capacity planning preserves parsed output and index alignment",
          "[GCodeProcessor][MoveCapacity]")
{
    GCodeProcessor ordinary, planned;
    PrintConfig config;
    ordinary.apply_config(config);
    planned.apply_config(config);
    const std::string prefix = "G90\nM83\nG1 X1 E1 F1200\n";
    ordinary.process_buffer(prefix);
    planned.process_buffer(prefix);
    const auto original_size = planned.result().moves.size();
    planned.reserve_additional_moves(4096);
    REQUIRE(planned.result().moves.size() == original_size);
    REQUIRE(planned.result().moves.capacity() >= original_size + 4096);
    REQUIRE(planned.result().object_id_by_move_id.capacity() >= original_size + 4096);
    const auto* storage = planned.result().moves.data();
    const auto* index_storage = planned.result().object_id_by_move_id.data();
    SECTION("estimate covers the batch") {
        for (int i = 0; i < 100; ++i) {
            const std::string line = "G1 X" + std::to_string(i + 2) + " E1\n";
            ordinary.process_buffer(line);
            planned.reserve_additional_moves(1);
            planned.process_buffer(line);
        }
        CHECK(planned.result().moves.data() == storage);
        CHECK(planned.result().object_id_by_move_id.data() == index_storage);
    }
    SECTION("underestimate still permits normal growth") {
        for (int i = 0; i < 6000; ++i) {
            const std::string line = "G1 X" + std::to_string(i + 2) + " E1\n";
            ordinary.process_buffer(line);
            planned.process_buffer(line);
        }
    }
    SECTION("zero and impossible hints do not change contents") {
        planned.reserve_additional_moves(0);
        planned.reserve_additional_moves(size_t(-1));
        CHECK(planned.result().moves.data() == storage);
        CHECK(planned.result().object_id_by_move_id.data() == index_storage);
    }
    const auto& a = ordinary.result();
    const auto& b = planned.result();
    REQUIRE(a.moves.size() == b.moves.size());
    CHECK(a.object_id_by_move_id == b.object_id_by_move_id);
    for (size_t i = 0; i < a.moves.size(); ++i) {
        CHECK(a.moves[i].position == b.moves[i].position);
        CHECK(a.moves[i].type == b.moves[i].type);
        CHECK(a.moves[i].feedrate == b.moves[i].feedrate);
        CHECK(a.moves[i].gcode_id == b.moves[i].gcode_id);
    }
}

TEST_CASE("Generated GCode ranges reject invalid boundaries before changing state",
          "[GCodeProcessor][TimeFlush][RangeBoundary]")
{
    GCodeProcessor processor;
    PrintConfig config;
    processor.apply_config(config);
    processor.process_buffer("G90\nM83\nG1 X1 E1 F600\n");
    const std::string source = "G1 X5 F1200\r\nG1 X9 F1800\n";
    size_t begin = 0, end = source.size();
    bool invalid_bounds = false;
    SECTION("start in a command") { begin = 3; }
    SECTION("end in a command") { end = 5; }
    SECTION("split CRLF") { end = source.find('\r') + 1; }
    SECTION("reversed bounds") { begin = 10; end = 5; invalid_bounds = true; }
    SECTION("end outside source") { end = source.size() + 1; invalid_bounds = true; }
    SECTION("start outside source") { begin = end = source.size() + 1; invalid_bounds = true; }
    const auto before = processor.time_flush_snapshot();
    const auto count = processor.result().moves.size();
    double feedrate = 600.;
    if (invalid_bounds) {
        CHECK_THROWS_AS(processor.process_buffer(source, begin, end), std::out_of_range);
        CHECK_THROWS_AS(processor.process_time_flush_moves(source, begin, end, feedrate), std::out_of_range);
    } else {
        CHECK_THROWS_AS(processor.process_buffer(source, begin, end), std::invalid_argument);
        CHECK_THROWS_AS(processor.process_time_flush_moves(source, begin, end, feedrate), std::invalid_argument);
    }
    CHECK(processor.result().moves.size() == count);
    CHECK(feedrate == 600.);
    const auto after = processor.time_flush_snapshot();
    for (size_t axis = 0; axis < 4; ++axis)
        CHECK(after.coordinate[axis] == before.coordinate[axis]);
    CHECK(after.absolute_xyz == before.absolute_xyz);
    CHECK(after.absolute_e == before.absolute_e);
    CHECK_NOTHROW(processor.process_buffer(source, 3, 3));
    CHECK_NOTHROW(processor.process_time_flush_moves(source, 3, 3, feedrate));
    CHECK(processor.result().moves.size() == count);
    CHECK(feedrate == 600.);
}
