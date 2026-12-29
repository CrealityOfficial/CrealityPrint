#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"

#include <boost/filesystem.hpp>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <string>

using namespace Slic3r;

namespace {
constexpr double filament_area = 1.75 * 1.75 * 0.25 * 3.14159265358979323846;

PrintConfig receiver_processor_config(GCodeFlavor flavor)
{
    PrintConfig config;
    config.gcode_flavor.value = flavor;
    config.filament_diameter.values = {1.75, 1.75};
    config.filament_colour.values = {"#111111", "#EEEEEE"};
    config.flush_volumes_matrix.values = {0., 0., 0., 0.};
    config.use_relative_e_distances.value = true;
    return config;
}

std::string role_tag(ExtrusionRole role)
{
    return ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) +
        ExtrusionEntity::role_to_string(role) + "\n";
}

double sum_volumes(const std::map<size_t, double>& volumes)
{
    double sum = 0.;
    for (const auto& item : volumes)
        sum += item.second;
    return sum;
}

std::string receiver_paths(bool markers)
{
    const std::string support_start = markers ? "; FLUSH_RECEIVER_START SUPPORT_BODY\n" : "";
    const std::string skeleton_start = markers ? "; FLUSH_RECEIVER_START SKELETON\n" : "";
    const std::string end = markers ? "; FLUSH_RECEIVER_END\n" : "";
    return "; multicolor_method = 0\n; flush_receiver_mode = 1\nG90\nM83\nT0\n;LAYER_CHANGE\n;Z:0.2\n;HEIGHT:0.2\nG1 Z0.2 F600\n" +
        role_tag(erSupportMaterial) + "G1 X10 Y0 E1 F600\nT1\n" + support_start +
        // Recovery inside a purpose scope is not receiving geometry and must
        // not be counted as extra support, receiver use or external flush.
        "G1 E-0.5 F1800\nG1 E0.5 F1800\nG1 X20 Y0 E2 F600\n" + end +
        "G1 X30 Y0 E1 F600\n" + role_tag(erInternalInfill) + skeleton_start +
        "G1 X40 Y0 E3 F600\n" + end + "G1 X50 Y0 E1 F600\n";
}

void stream_receiver_paths(GCodeProcessor& processor, const std::string& code, GCodeFlavor flavor)
{
    processor.apply_config(receiver_processor_config(flavor));
    processor.initialize("receiver-purpose-test.gcode");
    processor.process_buffer(code);
    processor.finalize(false);
}

struct ReceiverPurposeFile {
    boost::filesystem::path path = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("flush-receiver-purpose-%%%%-%%%%.gcode");
    ~ReceiverPurposeFile()
    {
        boost::system::error_code error;
        boost::filesystem::remove(path, error);
    }
};
}

TEST_CASE("Receiver purpose is a subset of ordinary material totals", "[FlushReceiver][GCodeProcessor]")
{
    for (GCodeFlavor flavor : {gcfMarlinFirmware, gcfKlipper}) {
        CAPTURE(int(flavor));
        GCodeProcessor tagged, untagged;
        stream_receiver_paths(tagged, receiver_paths(true), flavor);
        stream_receiver_paths(untagged, receiver_paths(false), flavor);
        const auto& stats = tagged.result().print_statistics;
        const auto& baseline = untagged.result().print_statistics;
        REQUIRE(stats.support_receiver_volumes_per_extruder.count(1) == 1);
        REQUIRE(stats.skeleton_receiver_volumes_per_extruder.count(1) == 1);
        CHECK(stats.support_receiver_volumes_per_extruder.at(1) == Approx(2. * filament_area));
        CHECK(stats.skeleton_receiver_volumes_per_extruder.at(1) == Approx(3. * filament_area));
        CHECK(sum_volumes(stats.support_volumes_per_extruder) == Approx(4. * filament_area));
        CHECK(sum_volumes(stats.model_volumes_per_extruder) == Approx(4. * filament_area));
        CHECK(sum_volumes(stats.total_volumes_per_extruder) == Approx(8. * filament_area));
        CHECK(stats.support_volumes_per_extruder == baseline.support_volumes_per_extruder);
        CHECK(stats.model_volumes_per_extruder == baseline.model_volumes_per_extruder);
        CHECK(stats.total_volumes_per_extruder == baseline.total_volumes_per_extruder);
        CHECK(stats.flush_per_filament == baseline.flush_per_filament);
        CHECK(baseline.support_receiver_volumes_per_extruder.empty());
        CHECK(baseline.skeleton_receiver_volumes_per_extruder.empty());

        size_t support_receivers = 0, skeleton_receivers = 0;
        for (const auto& move : tagged.result().moves) {
            if (move.flush_receiver_kind == 1) {
                ++support_receivers;
                CHECK(move.extrusion_role == erSupportMaterial);
                CHECK(move.extruder_id == 1);
            } else if (move.flush_receiver_kind == 2) {
                ++skeleton_receivers;
                CHECK(move.extrusion_role == erInternalInfill);
                CHECK(move.extruder_id == 1);
            }
        }
        CHECK(support_receivers == 1);
        CHECK(skeleton_receivers == 1);
    }
}

TEST_CASE("Receiver purpose also accounts for arc extrusion", "[FlushReceiver][GCodeProcessor][Arc]")
{
    for (GCodeFlavor flavor : {gcfMarlinFirmware, gcfKlipper}) {
        CAPTURE(int(flavor));
        const std::string code = "G90\nM83\nT0\n;LAYER_CHANGE\n;Z:0.2\n;HEIGHT:0.2\n"
            "G1 X0 Y0 Z0.2 F600\n" + role_tag(erSupportMaterial) +
            "; FLUSH_RECEIVER_START SUPPORT_BODY\nG3 X10 Y10 I0 J10 E2 F600\n"
            "; FLUSH_RECEIVER_END\nG2 X20 Y0 I0 J-10 E1 F600\n";
        GCodeProcessor processor;
        stream_receiver_paths(processor, code, flavor);
        const auto& stats = processor.result().print_statistics;
        REQUIRE(stats.support_receiver_volumes_per_extruder.count(0) == 1);
        CHECK(stats.support_receiver_volumes_per_extruder.at(0) == Approx(2. * filament_area));
        CHECK(sum_volumes(stats.support_volumes_per_extruder) == Approx(3. * filament_area));
        size_t tagged_arcs = 0;
        for (const auto& move : processor.result().moves)
            if (move.flush_receiver_kind == 1) {
                ++tagged_arcs;
                CHECK(move.is_arc_move());
                CHECK(move.extrusion_role == erSupportMaterial);
                CHECK(move.extruder_id == 0);
            }
        CHECK(tagged_arcs == 1);
    }
}

TEST_CASE("Saved receiver markers reconstruct purpose on reload and reset", "[FlushReceiver][GCodeProcessor][Reload]")
{
    ReceiverPurposeFile file;
    const std::string code = receiver_paths(true);
    {
        std::ofstream output(file.path.string(), std::ios::binary);
        REQUIRE(output.good());
        output.write(code.data(), static_cast<std::streamsize>(code.size()));
        REQUIRE(output.good());
    }
    GCodeProcessor streamed, reopened;
    stream_receiver_paths(streamed, code, gcfMarlinFirmware);
    reopened.apply_config(receiver_processor_config(gcfMarlinFirmware));
    reopened.process_file(file.path.string(), nullptr, false);
    CHECK_FALSE(reopened.result().multicolor_method);
    CHECK(reopened.result().flush_receiver_mode);
    const auto& expected = streamed.result().print_statistics;
    const auto& actual = reopened.result().print_statistics;
    CHECK(actual.support_receiver_volumes_per_extruder == expected.support_receiver_volumes_per_extruder);
    CHECK(actual.skeleton_receiver_volumes_per_extruder == expected.skeleton_receiver_volumes_per_extruder);
    CHECK(actual.total_volumes_per_extruder == expected.total_volumes_per_extruder);
    CHECK(std::count_if(reopened.result().moves.begin(), reopened.result().moves.end(), [](const auto& move) {
        return move.flush_receiver_kind != 0;
    }) == 2);

    // A new export/import must neither inherit a purpose scope nor old counts.
    reopened.reset();
    stream_receiver_paths(reopened, receiver_paths(false), gcfMarlinFirmware);
    CHECK(reopened.result().print_statistics.support_receiver_volumes_per_extruder.empty());
    CHECK(reopened.result().print_statistics.skeleton_receiver_volumes_per_extruder.empty());
    CHECK(std::none_of(reopened.result().moves.begin(), reopened.result().moves.end(), [](const auto& move) {
        return move.flush_receiver_kind != 0;
    }));
}

TEST_CASE("Explicit receiver accounting never invents matrix purge with the legacy flag off", "[FlushReceiver][GCodeProcessor]")
{
    GCodeProcessor processor;
    PrintConfig config = receiver_processor_config(gcfMarlinFirmware);
    config.multicolor_method.value = false;
    config.flush_volumes_matrix.values = {0., 150., 150., 0.};
    processor.apply_config(config);
    processor.initialize("receiver-no-matrix-fallback.gcode");
    processor.process_buffer(receiver_paths(true));
    processor.finalize(false, 0.f, 0.f, false);
    CHECK_FALSE(processor.result().multicolor_method);
    CHECK(processor.result().flush_receiver_mode);
    CHECK(sum_volumes(processor.result().print_statistics.flush_per_filament) == Approx(0.));
    CHECK(sum_volumes(processor.result().print_statistics.total_volumes_per_extruder) == Approx(8. * filament_area));
}

TEST_CASE("Receiver fallback diagnostics survive handoff reload and reset", "[FlushReceiver][GCodeProcessor][Diagnostics]")
{
    const std::vector<std::string> reasons {
        "Disable Exclude objects to reuse support.",
        "Before-layer G-code supports only literal E-only resets."
    };
    const std::string metadata = "; flush_receiver_diagnostic = " + reasons[0] + "\r\n" +
        "; flush_receiver_diagnostic = " + reasons[1] + "\n" +
        "; flush_receiver_diagnostic = " + reasons[0] + "\n";
    const std::string code = metadata + receiver_paths(false);
    GCodeProcessor streamed;
    stream_receiver_paths(streamed, code, gcfKlipper);
    CHECK(streamed.result().flush_receiver_diagnostics == reasons);
    CHECK(streamed.result().print_statistics.support_receiver_volumes_per_extruder.empty());

    GCodeProcessorResult assigned, handed_off;
    assigned = streamed.result();
    handed_off.take(std::move(streamed.result()));
    CHECK(assigned.flush_receiver_diagnostics == reasons);
    CHECK(handed_off.flush_receiver_diagnostics == reasons);
    assigned.reset();
    handed_off.reset();
    CHECK(assigned.flush_receiver_diagnostics.empty());
    CHECK(handed_off.flush_receiver_diagnostics.empty());

    ReceiverPurposeFile file;
    {
        std::ofstream output(file.path.string(), std::ios::binary);
        REQUIRE(output.good());
        output.write(code.data(), static_cast<std::streamsize>(code.size()));
    }
    GCodeProcessor reopened;
    reopened.apply_config(receiver_processor_config(gcfKlipper));
    reopened.process_file(file.path.string(), nullptr, false);
    CHECK(reopened.result().flush_receiver_diagnostics == reasons);
    reopened.reset();
    stream_receiver_paths(reopened, receiver_paths(false), gcfKlipper);
    CHECK(reopened.result().flush_receiver_diagnostics.empty());
}


TEST_CASE("Preview extrusion volumes follow firmware-specific G90 G91 and E overrides",
          "[FlushReceiver][GCodeProcessor][ExtrusionMode]")
{
    const GCodeFlavor flavor = GENERATE(gcfMarlinFirmware, gcfKlipper);
    const bool m83_then_g90 = GENERATE(false, true);
    const bool marlin = flavor == gcfMarlinFirmware;
    const double physical_filament = marlin != m83_then_g90 ? 2. : 1.;
    INFO("firmware " << int(flavor) << ", M83 then G90 " << m83_then_g90);
    // Both moves command the SAME E coordinate. Their physical contribution is
    // one millimetre in absolute E, two in relative E. Marlin G90/G91 clear the
    // previous M82/M83 override; Klipper's extrusion mode remains independent.
    // Use ordinary support motion so preview volume, total accounting and the
    // receiver subset all have to agree, without relying on purge metadata.
    const std::string code = "G90\nM83\nT0\n;LAYER_CHANGE\n;Z:0.2\n;HEIGHT:0.2\n"
        "G1 X0 Y0 Z0.2 F600\n" + role_tag(erSupportMaterial) +
        (m83_then_g90 ? "M83\nG90\n" : "M82\nG91\n") +
        "G92 E0\n; FLUSH_RECEIVER_START SUPPORT_BODY\nG1 X10 E1 F600\n"
        "G1 X20 E1 F600\n; FLUSH_RECEIVER_END\n";
    GCodeProcessor processor;
    stream_receiver_paths(processor, code, flavor);
    const auto& stats = processor.result().print_statistics;
    CHECK(sum_volumes(stats.support_volumes_per_extruder) == Approx(physical_filament * filament_area));
    CHECK(sum_volumes(stats.support_receiver_volumes_per_extruder) == Approx(physical_filament * filament_area));
    CHECK(sum_volumes(stats.total_volumes_per_extruder) == Approx(physical_filament * filament_area));
    CHECK(sum_volumes(stats.skeleton_receiver_volumes_per_extruder) == 0.);
    CHECK(sum_volumes(stats.model_volumes_per_extruder) == 0.);
}
