#include "GCodeState.hpp"

#include "../../Exception.hpp"
#include "../../LocalesUtils.hpp"
#include "../../PrintConfig.hpp"
#include "../../GCode/CustomGCodeParsingInternal.hpp"

#include <fast_float/fast_float.h>

#include <algorithm>
#include <cfenv>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string_view>

namespace Slic3r::FlushReceiver {

using Slic3r::detail::custom_gcode::is_toolchange_line_for_extruder;
using Slic3r::detail::custom_gcode::parse_axis_value;
using Slic3r::detail::custom_gcode::parse_g_command;

namespace {

// Only accept complete writer-style G0..G3 lines. The script scanner also
// treats the 'e' in an exponent as an E word, so fixed notation and separated
// unique axes are essential. Never commit partially parsed values on fallback.
struct GeneratedMove {
    enum Axis : unsigned { X, Y, Z, E, F, I, J };
    static constexpr std::string_view axes = "XYZEFIJ";
    double values[axes.size()];
    unsigned present = 0;

    bool parse(std::string_view line)
    {
        if (line.size() < 4 || line[0] != 'G' || line[1] < '0' || line[1] > '3' || line[2] != ' ')
            return false;
        const char* p = line.data() + 2;
        const char* end = line.data() + line.size();
        while (p < end && *p != ';') {
            if (*p != ' ' && *p != '\r' && *p != '\t')
                return false;
            do { ++p; } while (p < end && (*p == ' ' || *p == '\r' || *p == '\t'));
            if (p == end || *p == ';')
                break;
            const auto axis = axes.find(*p++);
            if (axis == axes.npos || (present & (1u << axis)))
                return false;
            const auto parsed = fast_float::from_chars(p, end, values[axis], fast_float::chars_format::fixed);
            // Keep unusual precision, nonfinite values and extensions on strtod.
            if (parsed.ec != std::errc{} || parsed.ptr - p > 15 || !std::isfinite(values[axis]))
                return false;
            present |= 1u << axis;
            p = parsed.ptr;
        }
        return present != 0;
    }

    bool get(unsigned axis, double& value) const
    {
        if (!(present & (1u << axis)))
            return false;
        value = values[axis];
        return true;
    }
};

// The ordinary template path historically synchronized Z only. An internal
// receiver needs a trustworthy XYZ/E starting state before its first travel.
// Track explicit machine motion and E modes through the COMPLETE lifecycle,
// including filament end/start scripts. Loading macros remain unchanged and
// receive no purge credit. Unsupported persistent coordinate changes fail the
// temporary export rather than generate a travel from an invented position.
FlushReceiverTemplateState audit_state(
    std::string_view gcode, Vec3d position, const Vec2d& xy_offset,
    unsigned int target_tool, bool relative_e, double e_position, GCodeFlavor flavor,
    FlushReceiverTemplateContext context, double initial_retracted, double incoming_retracted_at_toolchange,
    bool generated_fragment)
{
    FlushReceiverTemplateState state;
    state.position = position;
    state.retracted = initial_retracted;
    state.saw_target_tool = context == FlushReceiverTemplateContext::Initialization;
    Vec3d coordinate_offset(xy_offset.x(), xy_offset.y(), 0.);
    const Vec3d initial_offset = coordinate_offset;
    bool relative_xyz = false;
    bool inside_flush = generated_fragment;
    if (generated_fragment && context == FlushReceiverTemplateContext::ToolChange) {
        // Equivalent to the synthetic target T immediately before FLUSH_START.
        state.target_toolchange_count = 1;
        state.saw_target_tool = true;
        state.retracted = incoming_retracted_at_toolchange;
    }
    const auto parse_marker = [&](std::string_view line) {
        // Raw template branches can be balanced while their EXPANDED output
        // is not. Only standalone comment markers define physical purge here:
        // quoted/display text or a marker-looking suffix after an actual motion
        // must not open a budget window. Synthetic member audits use the same
        // paired standalone comments and therefore retain their normal scope.
        const auto marker_is = [&](std::string_view marker) {
            return line.substr(0, marker.size()) == marker &&
                (line.size() == marker.size() ||
                 std::isspace(static_cast<unsigned char>(line[marker.size()])));
        };
        if (marker_is("; FLUSH_START")) {
            if (inside_flush)
                throw Slic3r::SlicingError("Expanded flush receiver template contains nested FLUSH_START markers.");
            inside_flush = true;
        } else if (marker_is("; FLUSH_END")) {
            if (!inside_flush)
                throw Slic3r::SlicingError("Expanded flush receiver template contains FLUSH_END without FLUSH_START.");
            inside_flush = false;
        }
    };
    const auto parse_script_command = [&](const std::string& line, size_t comment) {
        const int command = parse_g_command(line, comment);
        size_t scan = 0;
        while (scan < comment && (line[scan] == ' ' || line[scan] == '\t'))
            ++scan;
        if (scan < comment && (line[scan] == 'M' || line[scan] == 'm')) {
            char* number_end = nullptr;
            const long m = std::strtol(line.c_str() + scan + 1, &number_end, 10);
            if (number_end != line.c_str() + scan + 1) {
                if (m == 82) relative_e = false;
                if (m == 83) relative_e = true;
                // A receiver's nominal E and final XYZ only prove physical
                // cleaning while firmware calibration, motor enablement and
                // tool/coordinate offsets retain their incoming meanings.
                if (m == 18 || m == 84 || m == 92 || m == 206 || m == 218 || m == 290 || m == 428)
                    throw Slic3r::SlicingError("Flush receiver template changes motor, extrusion calibration or coordinate state.");
                double value = 0.;
                if (m == 221 && parse_axis_value(line, comment, 'S', value) &&
                    (!std::isfinite(value) || std::abs(value - 100.) > 1e-6))
                    throw Slic3r::SlicingError("Flush receivers require firmware extrusion flow at 100 percent.");
                if (m == 200 && (!parse_axis_value(line, comment, 'D', value) ||
                    !std::isfinite(value) || std::abs(value) > EPSILON))
                    throw Slic3r::SlicingError("Flush receivers do not support volumetric firmware E addressing.");
                if (m == 98 || m == 99 || m == 120 || m == 121 || m == 600 || m == 701 || m == 702 ||
                    (m >= 810 && m <= 819))
                    throw Slic3r::SlicingError("Flush receiver template invokes an untracked firmware script or modal-state stack.");
            }
        }
        const std::string_view command_text(line.data() + scan, comment - scan);
        const std::string_view token = command_text.substr(0, command_text.find_first_of(" \t\r"));
        const bool numeric_command = token.size() > 1 &&
            (token[0] == 'G' || token[0] == 'g' || token[0] == 'M' || token[0] == 'm' ||
             token[0] == 'T' || token[0] == 't') && token[1] >= '0' && token[1] <= '9';
        if (numeric_command && (token[0] == 'G' || token[0] == 'g')) {
            char* number_end = nullptr;
            std::strtol(line.c_str() + scan + 1, &number_end, 10);
            // Only the tracked XY-plane movement and addressing capabilities
            // are supported. Decimal G codes must not be truncated to another
            // mode (for example G90.1 is not G90), and unknown motion cannot
            // leave a trustworthy receiver-entry position behind.
            if (*number_end == '.')
                throw Slic3r::SlicingError("Flush receiver template uses an unsupported decimal G command.");
            switch (command) {
            case 0: case 1: case 2: case 3: case 4: case 17: case 21: case 90: case 91: case 92:
                break;
            default:
                throw Slic3r::SlicingError("Flush receiver template uses an unsupported G command.");
            }
        }
        if (!token.empty() && !numeric_command) {
            // These built-in Klipper commands have no implicit XYZ/E motion.
            // Unknown named macros have arbitrary effects and cannot satisfy
            // this first version's physical-state and cleaning-budget proof.
            static constexpr const char* safe_commands[] = {
                "SET_VELOCITY_LIMIT", "SET_PRESSURE_ADVANCE", "SET_HEATER_TEMPERATURE",
                "TEMPERATURE_WAIT", "SET_FAN_SPEED", "EXCLUDE_OBJECT_START", "EXCLUDE_OBJECT_END"};
            bool safe = false;
            for (const char* known : safe_commands)
                safe = safe || token == known;
            if (!safe)
                throw Slic3r::SlicingError("Flush receiver template invokes an unsupported named firmware macro.");
        }
        if (is_toolchange_line_for_extruder(line, comment, target_tool)) {
            ++state.target_toolchange_count;
            state.saw_target_tool = true;
            // Complete templates own incoming loading/recovery (default zero).
            // The legacy internal T prefix instead keeps the incoming writer's
            // existing recovery debt; pure-E recovery earns no cleaning credit.
            state.retracted = incoming_retracted_at_toolchange;
        } else if (numeric_command && (token[0] == 'T' || token[0] == 't')) {
            ++state.foreign_toolchange_count;
            state.saw_target_tool = false;
        }
        if (command == 90 || command == 91) {
            relative_xyz = command == 91;
            // Marlin G90/G91 clears the M82/M83 override for E; Klipper keeps
            // its independent E mode. Ignoring this distinction can count two
            // identical absolute E coordinates as two physical purge moves.
            if (flavor == gcfMarlinLegacy || flavor == gcfMarlinFirmware)
                relative_e = relative_xyz;
        }
        if (command == 20 || command == 28 || command == 29 || command == 51 || command == 52 || command == 53 ||
            (command >= 54 && command <= 59) || command == 68 || command == 69 || command == 10 || command == 11)
            throw Slic3r::SlicingError("Flush receiver template uses unsupported homing, coordinate or firmware-retraction commands.");
        return command;
    };

    const bool use_generated_moves = std::fegetround() == FE_TONEAREST && is_decimal_separator_point();
    // Only the general script parser needs an isolated NUL-terminated line.
    std::string line;
    size_t pos = 0;
    while (pos < gcode.size()) {
        const size_t line_end = gcode.find('\n', pos);
        const size_t end = line_end == std::string::npos ? gcode.size() : line_end;
        const std::string_view text = gcode.substr(pos, end - pos);
        pos = end < gcode.size() ? end + 1 : end;
        GeneratedMove move;
        const bool generated = use_generated_moves && move.parse(text);
        size_t comment = 0;
        int command;
        if (generated) {
            command = text[1] - '0';
        } else {
            const size_t first = text.find_first_not_of(" \t\r");
            if (first == std::string_view::npos)
                continue;
            if (text[first] == ';') {
                parse_marker(text.substr(first));
                continue;
            }
            line.assign(text);
            comment = std::min(line.find(';'), line.size());
            command = parse_script_command(line, comment);
        }
        const auto axis_value = [&](unsigned axis, double& value) {
            return generated ? move.get(axis, value) : parse_axis_value(line, comment, GeneratedMove::axes[axis], value);
        };
        if (command == 0 || command == 1 || command == 2 || command == 3) {
            double feedrate = 0.;
            if (axis_value(GeneratedMove::F, feedrate))
                state.feedrate_mm_min = feedrate;
        }
        if (command == 0 || command == 1 || command == 2 || command == 3 || command == 92) {
            const Vec3d motion_start = state.position;
            for (unsigned axis = GeneratedMove::X; axis <= GeneratedMove::Z; ++axis) {
                double value = 0.;
                if (axis_value(axis, value)) {
                    // Unknown initial XYZ cannot prove even an apparently
                    // zero offset reset: the writer's placeholder may differ
                    // from the real position left by the startup macro.
                    if (command == 92 && context == FlushReceiverTemplateContext::Initialization)
                        throw Slic3r::SlicingError("Flush receiver initialization cannot reset unknown XYZ coordinates.");
                    if (command == 92)
                        coordinate_offset(axis) = state.position(axis) - value;
                    else if (relative_xyz)
                        state.position(axis) += value;
                    else
                        state.position(axis) = value + coordinate_offset(axis);
                }
            }
            double e = 0.;
            if (axis_value(GeneratedMove::E, e)) {
                if (!std::isfinite(e) || !std::isfinite(e_position))
                    throw Slic3r::SlicingError("Flush receiver template contains a nonfinite extrusion coordinate.");
                if (command == 92) {
                    e_position = e;
                } else {
                    const double dE = relative_e ? e : e - e_position;
                    if (!std::isfinite(dE))
                        throw Slic3r::SlicingError("Flush receiver template overflows its extrusion delta.");
                    e_position = relative_e ? e_position + e : e;
                    if (state.saw_target_tool) {
                        if (dE < 0.)
                            state.retracted -= dE;
                        else {
                            const double deposited = std::max(0., dE - state.retracted);
                            state.retracted = std::max(0., state.retracted - dE);
                            if (inside_flush) {
                                state.outside_filament += deposited;
                                bool xy_motion = (state.position.head<2>() - motion_start.head<2>()).squaredNorm() > 0.;
                                if (command == 2 || command == 3) {
                                    double i = 0., j = 0.;
                                    xy_motion = xy_motion ||
                                        (axis_value(GeneratedMove::I, i) && i != 0.) ||
                                        (axis_value(GeneratedMove::J, j) && j != 0.);
                                }
                                if (xy_motion)
                                    state.outside_motion_filament += deposited;
                            }
                        }
                    }
                }
            }
        }
    }
    if (generated_fragment)
        parse_marker("; FLUSH_END");
    // No markers is valid for initialization, an internal T-only prefix or a
    // native non-purge fragment. Once START appears it must close IN THIS
    // lifecycle, so later filament-start/recovery E cannot be borrowed as purge.
    if (inside_flush)
        throw Slic3r::SlicingError("Expanded flush receiver template leaves FLUSH_START without FLUSH_END.");
    state.relative_xyz = relative_xyz;
    state.relative_e = relative_e;
    state.e_position = e_position;
    if ((coordinate_offset - initial_offset).norm() > EPSILON || !state.position.allFinite())
        throw Slic3r::SlicingError("Flush receiver template leaves an unsupported coordinate offset.");
    if (!std::isfinite(e_position) || !std::isfinite(state.retracted) || !std::isfinite(state.outside_filament) ||
        !std::isfinite(state.outside_motion_filament))
        throw Slic3r::SlicingError("Flush receiver template overflows its extrusion accounting.");
    return state;
}

} // namespace

FlushReceiverTemplateState flush_receiver_template_state(
    const std::string& gcode, Vec3d position, const Vec2d& xy_offset,
    unsigned int target_tool, bool relative_e, double e_position, GCodeFlavor flavor,
    FlushReceiverTemplateContext context, double initial_retracted, double incoming_retracted_at_toolchange)
{
    return audit_state(gcode, position, xy_offset, target_tool, relative_e, e_position, flavor,
                       context, initial_retracted, incoming_retracted_at_toolchange, false);
}

FlushReceiverTemplateState flush_receiver_generated_state(
    std::string_view gcode, Vec3d position, const Vec2d& xy_offset,
    unsigned int target_tool, bool relative_e, double e_position, GCodeFlavor flavor,
    FlushReceiverTemplateContext context, double initial_retracted)
{
    if (!gcode.empty() && gcode.back() != '\n') {
        // A suffix attached to the last command is not a standalone marker.
        // Preserve the original scanner's errors even for malformed fragments.
        std::string framed;
        if (context == FlushReceiverTemplateContext::ToolChange)
            framed = "T" + std::to_string(target_tool) + "\n";
        framed += "; FLUSH_START\n";
        framed += gcode;
        framed += "; FLUSH_END\n";
        return flush_receiver_template_state(framed, position, xy_offset, target_tool, relative_e,
                                             e_position, flavor, context, initial_retracted);
    }
    return audit_state(gcode, position, xy_offset, target_tool, relative_e, e_position, flavor,
                       context, initial_retracted, 0., true);
}

FlushReceiverTemplateState NativeSupportMotionAudit::inspect(
    std::string_view output, const Vec3d& position, const Vec2d& xy_offset, unsigned int tool,
    bool relative_e, double e_position, GCodeFlavor flavor, double retracted)
{
    constexpr std::size_t max_bytes = 64 * 1024;
    const bool reusable = !output.empty() && output.size() <= max_bytes &&
        std::fegetround() == FE_TONEAREST && is_decimal_separator_point();
    if (reusable && output.size() == m_output.size() &&
        tool == m_tool && relative_e == m_relative_e && flavor == m_flavor &&
        e_position == m_e_position && retracted == m_retracted &&
        position == m_position && xy_offset == m_xy_offset && output == std::string_view(m_output)) {
        ++m_hits;
        return m_state;
    }

    invalidate();
    ++m_scans;
    auto state = flush_receiver_generated_state(output, position, xy_offset, tool, relative_e,
        e_position, flavor, FlushReceiverTemplateContext::Initialization, retracted);
    if (reusable) {
        m_output.assign(output.data(), output.size());
        m_position = position;
        m_xy_offset = xy_offset;
        m_tool = tool;
        m_relative_e = relative_e;
        m_e_position = e_position;
        m_flavor = flavor;
        m_retracted = retracted;
        m_state = state;
    }
    return state;
}

} // namespace Slic3r::FlushReceiver
