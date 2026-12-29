#include <catch2/catch.hpp>

#include "libslic3r/FDM/FlushReceiver/Execution.hpp"

#include <string>

using namespace Slic3r::FlushReceiver;

namespace {
std::string marked_template(const std::string& body)
{
    return "T[next_extruder]\nM83\n; FLUSH_START\n" + body + "\n; FLUSH_END\n";
}

void require_admitted(const std::string& text)
{
    INFO("raw template:\n" << text);
    const auto admission = inspect_flush_receiver_template(text);
    CHECK(static_cast<bool>(admission));
    CHECK(admission.failure == TemplateAdmissionFailure::None);
    CHECK(admission.target_tool);
    CHECK(admission.markers);
}

void require_rejected(const std::string& text, TemplateAdmissionFailure reason)
{
    INFO("raw template:\n" << text);
    const auto admission = inspect_flush_receiver_template(text);
    CHECK_FALSE(static_cast<bool>(admission));
    CHECK(admission.failure == reason);
}
} // namespace

TEST_CASE("Receiver template admission also permits parameterized extrusion",
          "[FlushReceiver][Template][Admission]")
{
    // The fifth segment is part of the native change-filament placeholder ABI.
    // A full arithmetic expression is just as parameterized as a direct value.
    for (const std::string& body : {
             "G1 E[flush_length] F200",
             "G1 E{flush_length} F200",
             "G0 E{flush_length_5} F200",
             "G1 E{(flush_length_1 - 10) * 0.23} F{new_filament_e_feedrate}",
             "G1 E{flush_length_1 + flush_length_2 + flush_length_3 + flush_length_4 + flush_length_5 - 3} F200"})
        require_admitted(marked_template(body));

    require_admitted(" \tT{next_extruder}\r\nM83\r\n  ; FLUSH_START\r\n"
                     "G1 E{flush_length_5 / 2} F200 ; real expression\r\n  ; FLUSH_END\r\n");
}

TEST_CASE("Receiver template admission retains every complete flush block",
          "[FlushReceiver][Template][Admission]")
{
    require_admitted(
        "T[next_extruder]\nM83\n"
        "{if flush_length_1 > 1}\n; FLUSH_START\nG1 E{flush_length_1}\n; FLUSH_END\n{endif}\n"
        "G0 X277\n"
        "{if flush_length_5 > 1}\n; FLUSH_START\nG1 E{flush_length_5}\n; FLUSH_END\n{endif}\n");
}

TEST_CASE("Receiver template requires a real incoming tool command",
          "[FlushReceiver][Template][Admission]")
{
    require_rejected("", TemplateAdmissionFailure::EmptyTemplate);
    for (const std::string& prefix : {
             "; T[next_extruder]\n", "M117 T[next_extruder]\n", "T0\n",
             "T[previous_extruder]\n", "VENDOR_T[next_extruder]\n"})
        require_rejected(prefix + "; FLUSH_START\nG1 E[flush_length]\n; FLUSH_END\n",
                         TemplateAdmissionFailure::MissingTargetTool);
}

TEST_CASE("Receiver template rejects incomplete or nested accounting markers",
          "[FlushReceiver][Template][Admission]")
{
    for (const std::string& body : {
             "G1 E[flush_length]\n",
             "; FLUSH_START\nG1 E[flush_length]\n",
             "; FLUSH_END\nG1 E[flush_length]\n",
             "; FLUSH_END\n; FLUSH_START\nG1 E[flush_length]\n; FLUSH_END\n",
             "; FLUSH_START\n; FLUSH_START\nG1 E[flush_length]\n; FLUSH_END\n; FLUSH_END\n",
             "; FLUSH_START\nG1 E[flush_length]\n; FLUSH_END\n; FLUSH_END\n",
             "G1 E[flush_length] ; FLUSH_START\n; FLUSH_END\n"})
        require_rejected("T[next_extruder]\n" + body, TemplateAdmissionFailure::InvalidFlushMarkers);
}

TEST_CASE("Fixed purge templates do not require flush placeholders", "[FlushReceiver][Template][Admission]")
{
    require_admitted(marked_template("G1 E10 F60\nG1 E27 F200"));
    require_admitted(marked_template("G1 E0 F200"));
    require_rejected("{message = \"not executable\nT[next_extruder]\n; FLUSH_START\n"
                     "G1 E40\n; FLUSH_END\n\"}\n",
                     TemplateAdmissionFailure::MissingTargetTool);
}

TEST_CASE("Raw template admission does not claim positive or monotonic purge volume",
          "[FlushReceiver][Template][Admission][BudgetBoundary]")
{
    // Raw inspection checks the handoff structure. Expansion and modal/tool
    // validation still happen at export; outside volume is the template's policy.
    require_admitted(marked_template("G1 E{-flush_length}"));
    require_admitted(marked_template(
        "G1 E3 F60\n"
        "{if flush_length_1 + flush_length_2 + flush_length_3 + flush_length_4 + flush_length_5 > 40}\n"
        "G1 E{flush_length_1 + flush_length_2 + flush_length_3 + flush_length_4 + flush_length_5 - 10} F200\n"
        "{else}\nG1 E37 F200\n{endif}"));
}
