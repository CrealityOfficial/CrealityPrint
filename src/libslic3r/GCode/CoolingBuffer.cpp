#include "../GCode.hpp"
#include <sstream>
#include "../GCodeReader.hpp"
#include "../Exception.hpp"
#include "CoolingBuffer.hpp"
#include "FloatingShellCooling.hpp"
#include "libslic3r/Geometry/ArcWelder.hpp"
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/log/trivial.hpp>
#include <iostream>
#include <iterator>
#include <cstring>
#include <string_view>
#include <utility>
#include <float.h>
#include <limits>
#include <numeric>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#if 0
    #define DEBUG
    #define _DEBUG
    #undef NDEBUG
#endif

#include <assert.h>
#include <fast_float/fast_float.h>

namespace Slic3r {
#define MAX_ADDITIONAL_LAYES 4

const constexpr float SEGMENT_SPLIT_EPSILON = 10. * GCodeFormatter::XYZ_EPSILON;
static float s_last_nonzero_z = 0.f;
static bool  s_force_z_on_next_xy_move = false;
static bool  s_forced_first_layer_z = false;
static float s_forced_z_value = 0.f;

namespace {
struct OverhangFanRegion
{
    const CoolingLine* start_marker = nullptr;
    const CoolingLine* end_marker   = nullptr;
    double length                   = 0.;
    double gap_before               = std::numeric_limits<double>::infinity();
    double width                    = 0.;
    size_t merged_into              = size_t(-1);
};

struct OverhangFanEvent
{
    enum class Type { Start, End, Move, Boundary, CustomFanBoundary };

    size_t line_start = 0;
    Type type         = Type::Move;
    const CoolingLine* marker = nullptr;
    double length     = 0.;
    double width      = 0.;
};

static double overhang_fan_min_region_length(double width)
{
    return std::max(3.0, 6.0 * width);
}

static double overhang_fan_gap_merge_length(double width)
{
    return std::max(2.0, 4.0 * width);
}

enum class LayerStartFan { Normal, Overhang, SupportInterface };
constexpr unsigned int automatic_fan_marker_types =
    CoolingLine::TYPE_OVERHANG_FAN_START | CoolingLine::TYPE_OVERHANG_FAN_END |
    CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START | CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_END;
constexpr unsigned int forced_fan_marker_types =
    CoolingLine::TYPE_FORCE_RESUME_FAN | CoolingLine::TYPE_FORCE_FAN_ON_TOOL_CHANGE |
    CoolingLine::TYPE_FORCE_FAN_AFTER_TOOL_CHANGE;

// Only defer the layer's normal fan command across known layer preparation moves.
// Read raw lines as extrusion moves may be folded into an earlier speed-setting line.
static LayerStartFan layer_start_fan(const std::string& gcode, const std::vector<const CoolingLine*>& lines,
                                     const std::unordered_set<const CoolingLine*>& disabled_markers, bool relative_e,
                                     bool overhang_fan_control, bool support_interface_fan_control)
{
    const auto first_start = std::find_if(lines.begin(), lines.end(), [&](const CoolingLine* line) {
        return (overhang_fan_control && (line->type & CoolingLine::TYPE_OVERHANG_FAN_START) && disabled_markers.count(line) == 0) ||
               (support_interface_fan_control && (line->type & CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START));
    });
    if (first_start == lines.end())
        return LayerStartFan::Normal;

    // An adjacent end/start sequence is resolved as one transition by the writer.
    auto transition_start = first_start;
    while (transition_start != lines.begin()) {
        const CoolingLine* previous = *std::prev(transition_start);
        if (previous->line_end != (*transition_start)->line_start || !(previous->type & automatic_fan_marker_types))
            break;
        --transition_start;
    }

    bool safe_to_defer = true;
    bool known_e = relative_e;
    float absolute_e = 0.f;
    float retracted = 0.f;
    GCodeReader reader;
    reader.parse_buffer(gcode.substr(0, (*transition_start)->line_start), [&](GCodeReader& reader, const GCodeReader::GCodeLine& line) {
        const auto command = line.cmd();
        if (command.empty()) {
            // These markers may reapply fan settings or delimit custom operations.
            const std::string& raw = line.raw();
            if (raw.find(";_FORCE_") == std::string::npos && raw.find(";_SUPP_INTERFACE_FAN_END") == std::string::npos &&
                raw.find(";_OVERHANG_FAN_END") == std::string::npos && raw.find("; custom gcode") == std::string::npos &&
                raw.find(";_CUSTOM_FAN_CONTROL_") == std::string::npos)
                return;
        } else if (command == "G0" || command == "G1") {
            // Feedrate, travel, retract and unretract are allowed. Conservatively keep
            // the normal fan before any coordinated extrusion, in either E mode.
            if (!line.has_e())
                return;
            if (known_e && !line.has_x() && !line.has_y() && !line.has_z()) {
                const float delta_e = relative_e ? line.e() : line.e() - absolute_e;
                retracted -= delta_e;
                absolute_e = line.e();
                // An E-only purge is a boundary; only recover a preceding retract.
                if (retracted >= -EPSILON)
                    return;
            }
        } else if (command == "G92") {
            if (line.has_e() && !line.has_x() && !line.has_y() && !line.has_z()) {
                known_e = true;
                absolute_e = line.e();
                return;
            }
        } else if (command == "SET_VELOCITY_LIMIT" || command == "M204" || command == "M205" ||
                   command == "EXCLUDE_OBJECT_START" || command == "EXCLUDE_OBJECT_END") {
            return;
        }
        // Tool changes, fan commands, waits and unknown macros are boundaries.
        safe_to_defer = false;
        reader.quit_parsing();
    });
    if (!safe_to_defer)
        return LayerStartFan::Normal;
    return ((*first_start)->type & CoolingLine::TYPE_OVERHANG_FAN_START) ? LayerStartFan::Overhang : LayerStartFan::SupportInterface;
}

static std::unordered_set<const CoolingLine*> collect_disabled_overhang_fan_markers(const std::vector<const CoolingLine*>& lines)
{
    bool   has_overhang_fan_markers = false;
    size_t first_marker_line        = std::numeric_limits<size_t>::max();
    size_t last_marker_line         = 0;
    for (const CoolingLine* line : lines) {
        if (line->type & (CoolingLine::TYPE_OVERHANG_FAN_START | CoolingLine::TYPE_OVERHANG_FAN_END)) {
            has_overhang_fan_markers = true;
            first_marker_line = std::min(first_marker_line, line->line_start);
            last_marker_line  = std::max(last_marker_line, line->line_start);
        }
    }
    if (!has_overhang_fan_markers)
        return {};

    auto is_in_marker_span = [first_marker_line, last_marker_line](size_t line_start) {
        return first_marker_line <= line_start && line_start <= last_marker_line;
    };

    std::vector<OverhangFanEvent> events;
    events.reserve(lines.size());

    for (const CoolingLine* line : lines) {
        const double width = std::max(0.f, line->overhang_fan_width);
        if (line->type & CoolingLine::TYPE_OVERHANG_FAN_START) {
            events.push_back({line->line_start, OverhangFanEvent::Type::Start, line, 0., width});
        } else if (line->type & CoolingLine::TYPE_OVERHANG_FAN_END) {
            events.push_back({line->line_start, OverhangFanEvent::Type::End, line, 0., width});
        } else if (line->type & (CoolingLine::TYPE_CUSTOM_FAN_CONTROL_BEGIN | CoolingLine::TYPE_CUSTOM_FAN_CONTROL_END)) {
            events.push_back({line->line_start, OverhangFanEvent::Type::CustomFanBoundary, nullptr, 0., 0.});
        } else if (is_in_marker_span(line->line_start) &&
                   (line->type & (CoolingLine::TYPE_SET_TOOL | forced_fan_marker_types | CoolingLine::TYPE_EXECUTION_SEGMENT |
                                  CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START | CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_END))) {
            events.push_back({line->line_start, OverhangFanEvent::Type::Boundary, nullptr, 0., 0.});
        }

        if (!line->move_segments.empty()) {
            for (const GCodeMoveSegment& segment : line->move_segments) {
                if (is_in_marker_span(segment.line_start))
                    events.push_back({segment.line_start, OverhangFanEvent::Type::Move, nullptr, segment.length, 0.});
            }
        } else if (line->length() > 0.f && is_in_marker_span(line->line_start)) {
            events.push_back({line->line_start, OverhangFanEvent::Type::Move, nullptr, line->length(), 0.});
        }
    }

    std::sort(events.begin(), events.end(), [](const OverhangFanEvent& lhs, const OverhangFanEvent& rhs) {
        if (lhs.line_start != rhs.line_start)
            return lhs.line_start < rhs.line_start;
        return int(lhs.type) < int(rhs.type);
    });

    std::unordered_set<const CoolingLine*> disabled;
    std::vector<OverhangFanRegion> regions;

    const size_t no_region = size_t(-1);
    size_t current_region  = no_region;
    size_t previous_region = no_region;
    double gap_length      = 0.;

    for (const OverhangFanEvent& event : events) {
        if (event.type == OverhangFanEvent::Type::CustomFanBoundary) {
            // Never merge an automatic cooling region through a custom fan block,
            // even if its start marker was not followed by an end marker.
            current_region = no_region;
            previous_region = no_region;
            gap_length = 0.;
            continue;
        }
        if (event.type == OverhangFanEvent::Type::Start) {
            if (current_region == no_region) {
                regions.emplace_back();
                current_region = regions.size() - 1;
                OverhangFanRegion& region = regions.back();
                region.start_marker = event.marker;
                region.gap_before   = previous_region == no_region ? std::numeric_limits<double>::infinity() : gap_length;
                region.width        = event.width;
                gap_length          = 0.;
            } else if (event.marker != nullptr) {
                disabled.insert(event.marker);
            }
            continue;
        }

        if (event.type == OverhangFanEvent::Type::End) {
            if (current_region != no_region) {
                OverhangFanRegion& region = regions[current_region];
                region.end_marker = event.marker;
                region.width      = std::max(region.width, event.width);
                previous_region   = current_region;
                current_region    = no_region;
                gap_length        = 0.;
            } else if (event.marker != nullptr) {
                disabled.insert(event.marker);
            }
            continue;
        }

        if (event.type == OverhangFanEvent::Type::Boundary && current_region == no_region) {
            previous_region = no_region;
            gap_length      = 0.;
            continue;
        }

        if (event.type == OverhangFanEvent::Type::Move) {
            if (current_region != no_region)
                regions[current_region].length += event.length;
            else if (previous_region != no_region)
                gap_length += event.length;
        }
    }

    size_t root_region = no_region;
    for (size_t i = 0; i < regions.size(); ++i) {
        OverhangFanRegion& region = regions[i];
        if (root_region != no_region && regions[root_region].end_marker != nullptr && region.start_marker != nullptr && region.end_marker != nullptr) {
            const double merge_width = std::max(regions[root_region].width, region.width);
            if (region.gap_before <= overhang_fan_gap_merge_length(merge_width)) {
                disabled.insert(regions[root_region].end_marker);
                disabled.insert(region.start_marker);
                regions[root_region].length += region.gap_before + region.length;
                regions[root_region].width = merge_width;
                regions[root_region].end_marker = region.end_marker;
                region.merged_into = root_region;
                continue;
            }
        }
        root_region = i;
    }

    for (const OverhangFanRegion& region : regions) {
        if (region.merged_into != no_region || region.start_marker == nullptr || region.end_marker == nullptr)
            continue;
        if (region.length < overhang_fan_min_region_length(region.width)) {
            disabled.insert(region.start_marker);
            disabled.insert(region.end_marker);
        }
    }

    return disabled;
}
} // namespace

struct MotionZToken
{
    size_t offset;
    size_t length;
    double value;
};

// Read only a complete Z parameter of a motion command. Layer metadata, inline
// comments and firmware macros must not be sanitized or update the motion Z.
static std::optional<MotionZToken> motion_z_token(std::string_view line)
{
    const std::string_view code = line.substr(0, line.find_first_of(";\r\n"));
    size_t start = code.find_first_not_of(" \t");
    if (start == std::string_view::npos)
        return std::nullopt;
    size_t end = code.find_first_of(" \t", start);
    if (end == std::string_view::npos)
        return std::nullopt;
    const std::string_view command = code.substr(start, end - start);
    if (command != "G0" && command != "G1" && command != "G2" && command != "G3")
        return std::nullopt;

    while ((start = code.find_first_not_of(" \t", end)) != std::string_view::npos) {
        end = code.find_first_of(" \t", start);
        if (end == std::string_view::npos)
            end = code.size();
        if (code[start] == 'Z') {
            const char* first = code.data() + start + 1;
            const char* last = code.data() + end;
            if (first != last && *first == '+') {
                ++first;
                if (first != last && *first == '-')
                    return std::nullopt;
            }
            double value = 0.0;
            const auto parsed = fast_float::from_chars(first, last, value);
            if (parsed.ec == std::errc() && parsed.ptr == last && std::isfinite(value))
                return MotionZToken{ start, end - start, value };
            return std::nullopt;
        }
    }
    return std::nullopt;
}

// Cooling and the final compaction pass both receive lines without the LF.
static std::string_view without_trailing_cr(std::string_view line)
{
    if (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);
    return line;
}

static std::string finalize_cooling_buffer(std::string buffer)
{
    if (s_force_z_on_next_xy_move && s_forced_z_value > GCodeFormatter::XYZ_EPSILON) {
        GCodeG1Formatter z_formatter;
        z_formatter.emit_axis('Z', s_forced_z_value, GCodeFormatter::XYZF_EXPORT_DIGITS);
        const std::string z_line = z_formatter.string();

        ZaaIntervalTracker interval;
        size_t insert_pos = 0;
        bool inserted_or_found = false;
        while (insert_pos < buffer.size()) {
            size_t line_end = buffer.find('\n', insert_pos);
            if (line_end == std::string::npos)
                line_end = buffer.size();

            const std::string_view raw_line(buffer.data() + insert_pos, line_end - insert_pos);
            const ZaaIntervalMarker marker = interval.consume_line(raw_line);
            const bool zaa_preserved = marker != ZaaIntervalMarker::None || interval.inside();

            size_t p = insert_pos;
            while (p < line_end && (buffer[p] == ' ' || buffer[p] == '\t' || buffer[p] == '\r'))
                ++p;
            if (zaa_preserved || p == line_end || buffer[p] == ';') {
                insert_pos = (line_end < buffer.size()) ? line_end + 1 : line_end;
                continue;
            }

            size_t semicolon = buffer.find(';', insert_pos);
            if (semicolon != std::string::npos && semicolon > line_end)
                semicolon = std::string::npos;
            const size_t zpos = buffer.find('Z', insert_pos);
            const bool first_line_has_z = zpos != std::string::npos && zpos < line_end &&
                                          (semicolon == std::string::npos || zpos < semicolon);
            if (!first_line_has_z)
                buffer.insert(insert_pos, z_line);
            inserted_or_found = true;
            break;
        }

        if (inserted_or_found) {
            s_force_z_on_next_xy_move = false;
            s_forced_z_value = 0.f;
        }
    }

    // Compact only after a deletion. Keep the input size and line offsets fixed
    // until all original lines have been consumed; writes never overtake reads.
    const size_t input_size = buffer.size();
    size_t start = 0;
    size_t written = 0;
    std::string scratch;
    double last_z = (s_last_nonzero_z > GCodeFormatter::XYZ_EPSILON) ? s_last_nonzero_z : 0.0;
    ZaaIntervalTracker interval;
    while (start < input_size) {
        size_t end = buffer.find('\n', start);
        if (end == std::string::npos)
            end = input_size;

        const std::string_view raw_line(buffer.data() + start, end - start);
        const std::string_view marker_line = without_trailing_cr(raw_line);
        if (marker_line == FloatingShellCooling::start || marker_line == FloatingShellCooling::end) {
            // The cooling calculation has consumed this private line, including its speed-block boundary.
            start = end < input_size ? end + 1 : input_size;
            continue;
        }
        const ZaaIntervalMarker marker = interval.consume_line(raw_line);
        const bool zaa_preserved = marker != ZaaIntervalMarker::None || interval.inside();
        auto z = motion_z_token(raw_line);
        std::string_view output_line = raw_line;
        // Preserve the original predicate (including non-finite values) and
        // use the pre-scan global Z, not the locally accumulated last_z.
        if (!zaa_preserved && z &&
            !(std::abs(z->value) >= GCodeFormatter::XYZ_EPSILON ||
              s_last_nonzero_z <= GCodeFormatter::XYZ_EPSILON)) {
            scratch.assign(raw_line.data(), raw_line.size());
            scratch.erase(z->offset, z->length);
            output_line = scratch;
            // Another Z token may become the first token after deletion.
            z = motion_z_token(output_line);
        }
        if (z && z->value > GCodeFormatter::XYZ_EPSILON)
            last_z = z->value;

        if (!output_line.empty() && (written != start || output_line.data() != raw_line.data()))
            std::memmove(buffer.data() + written, output_line.data(), output_line.size());
        written += output_line.size();
        if (end < input_size)
            buffer[written++] = '\n';
        start = end < input_size ? end + 1 : input_size;
    }
    interval.finish_layer();
    buffer.resize(written);
    if (last_z > GCodeFormatter::XYZ_EPSILON)
        s_last_nonzero_z = float(last_z);
    return buffer;
}

GCodeEditor::GCodeEditor(GCode &gcodegen) : m_config(gcodegen.config()), m_toolchange_prefix(gcodegen.writer().toolchange_prefix()), m_current_extruder(0)
{
    this->reset(gcodegen.writer().get_position());

    s_force_z_on_next_xy_move = false;
    s_forced_first_layer_z = false;
    s_forced_z_value = 0.f;

    const std::vector<Extruder> &extruders = gcodegen.writer().extruders();
    m_extruder_ids.reserve(extruders.size());
    for (const Extruder &ex : extruders) {
        m_num_extruders = std::max(ex.id() + 1, m_num_extruders);
        m_extruder_ids.emplace_back(ex.id());
    }
}

void GCodeEditor::reset(const Vec3d &position)
{
    // BBS: add I and J axis to store center of arc
    m_current_pos.assign(7, 0.f);
    m_current_pos[AxisIdx::X] = float(position.x());
    m_current_pos[AxisIdx::Y] = float(position.y());
    // Initialize Z with provided position; if zero (unset), fall back to initial layer height to avoid emitting Z0.
    double init_z = position.z();
    if (std::abs(init_z) < GCodeFormatter::XYZ_EPSILON) {
        // fallback: try initial_layer_print_height, otherwise layer_height
        init_z = m_config.initial_layer_print_height.value;
        if (std::abs(init_z) < GCodeFormatter::XYZ_EPSILON)
            init_z = 0.2; // minimal sane default to avoid Z0 output
    }
    m_current_pos[AxisIdx::Z] = float(init_z);
    s_last_nonzero_z = float(init_z);
    m_current_pos[AxisIdx::E] = 0.f;
    m_current_pos[AxisIdx::F] = float(m_config.travel_speed.get_at(0));
    m_fan_speed = -1;
    m_additional_fan_speed = -1;
    m_current_fan_speed = -1;
    m_custom_fan_control_depth = 0;
    m_custom_fan_snapshot = {};
    m_custom_fan_output.reset();
    m_additional_fan_count = 0;
    m_zaa_interval.reset();
}

static void record_wall_lines(bool& flag, int& line_idx, PerExtruderAdjustments* adjustment, const std::pair<int, int>& node_pos)
{
    if (flag && line_idx < adjustment->lines.size()) {
        CoolingLine& ptr        = adjustment->lines[line_idx];
        ptr.outwall_smooth_mark = true;
        ptr.object_id           = node_pos.first;
        ptr.cooling_node_id     = node_pos.second;
        flag                    = false;
    }
}

static void mark_node_pos(bool&                   flag,
                          int&                    line_idx,
                          std::pair<int, int>&    node_pos,
                          const std::vector<int>& object_label,
                          int                     cooling_node_id,
                          int                     object_id,
                          PerExtruderAdjustments* adjustment)
{
    for (size_t object_idx = 0; object_idx < object_label.size(); ++object_idx) {
        if (object_label[object_idx] == object_id) {
            if (cooling_node_id == -1)
                break;
            line_idx        = adjustment->lines.size();
            flag            = true;
            node_pos.first  = object_idx;
            node_pos.second = cooling_node_id;
            break;
        }
    }
}

std::string emit_feedrate(const float feedrate)
{
    GCodeG1Formatter feedrate_formatter;
    feedrate_formatter.emit_f(std::floor(60. * feedrate + 0.5));

    return feedrate_formatter.string();
}

static std::string emit_extrusion(const Vec4f& position_start, const Vec4f& position_end, const bool use_relative_e_distances)
{
    constexpr int AxisZ = 2;
    GCodeG1Formatter extrusion_formatter;
    float start_z = position_start[AxisZ];
    if (std::abs(start_z) < GCodeFormatter::XYZ_EPSILON && s_last_nonzero_z > GCodeFormatter::XYZ_EPSILON)
        start_z = s_last_nonzero_z;
    for (int axis_idx = 0; axis_idx < 3; ++axis_idx) {
        float end_val = position_end[axis_idx];
        if (axis_idx == AxisZ) {
            if (std::abs(end_val) < GCodeFormatter::XYZ_EPSILON && start_z > GCodeFormatter::XYZ_EPSILON)
                end_val = start_z;
            if (end_val > GCodeFormatter::XYZ_EPSILON)
                s_last_nonzero_z = end_val;
        }
        float cmp_start = (axis_idx == AxisZ) ? start_z : position_start[axis_idx];
        if (cmp_start != end_val) {
            extrusion_formatter.emit_axis(char('X' + axis_idx), end_val, GCodeFormatter::XYZF_EXPORT_DIGITS);
        }
    }

    if (position_start[3] != position_end[3]) {
        extrusion_formatter.emit_axis('E', use_relative_e_distances ? (position_end[3] - position_start[3]) : position_end[3],
                                      GCodeFormatter::E_EXPORT_DIGITS);
    }

    return extrusion_formatter.string();
}

static std::string emit_arc(
    const Vec4f& position_start, const Vec4f& position_end, const Vec2f& ij_params, const bool is_ccw, const bool use_relative_e_distances)
{
    constexpr int AxisZ = 2;
    GCodeG2G3Formatter arc_formatter(is_ccw);
    float start_z = position_start[AxisZ];
    if (std::abs(start_z) < GCodeFormatter::XYZ_EPSILON && s_last_nonzero_z > GCodeFormatter::XYZ_EPSILON)
        start_z = s_last_nonzero_z;

    for (int axis_idx = 0; axis_idx < 3; ++axis_idx) {
        float end_val = position_end[axis_idx];
        if (axis_idx == AxisZ) {
            if (std::abs(end_val) < GCodeFormatter::XYZ_EPSILON && start_z > GCodeFormatter::XYZ_EPSILON)
                end_val = start_z;
            if (end_val > GCodeFormatter::XYZ_EPSILON)
                s_last_nonzero_z = end_val;
        }
        float cmp_start = (axis_idx == AxisZ) ? start_z : position_start[axis_idx];
        if (cmp_start != end_val) {
            arc_formatter.emit_axis(char('X' + axis_idx), end_val, GCodeFormatter::XYZF_EXPORT_DIGITS);
        }
    }

    arc_formatter.emit_axis('I', ij_params.x(), GCodeFormatter::XYZF_EXPORT_DIGITS);
    arc_formatter.emit_axis('J', ij_params.y(), GCodeFormatter::XYZF_EXPORT_DIGITS);

    if (position_start[3] != position_end[3]) {
        arc_formatter.emit_axis('E', use_relative_e_distances ? (position_end[3] - position_start[3]) : position_end[3],
                                GCodeFormatter::E_EXPORT_DIGITS);
    }

    return arc_formatter.string();
}

static std::pair<std::string, std::string> split_linear_segment(const GCodeMoveSegment& segment,
                                                                const float             split_at_length,
                                                                const bool              use_relative_e_distances)
{
    assert(segment.length > 0.f && !segment.is_arc());

    const float t               = std::clamp(split_at_length / segment.length, 0.f, 1.f);
    const Vec4f position_middle = Slic3r::lerp(segment.position_start, segment.position_end, t);

    return {emit_extrusion(segment.position_start, position_middle, use_relative_e_distances),
            emit_extrusion(position_middle, segment.position_end, use_relative_e_distances)};
}

static std::pair<std::string, std::string> split_arc_segment(const GCodeMoveSegment& segment,
                                                             const float             split_at_length,
                                                             const bool              use_relative_e_distances)
{
    assert(segment.length > 0.f && segment.is_arc() && (segment.type & CoolingLine::TYPE_G2G3_IJ));

    const Vec2f position_start = segment.position_start.head<2>();
    const Vec2f position_end   = segment.position_end.head<2>();
    const Vec2f arc_center     = position_start + segment.ij_params;

    const Vec2f position_middle = Geometry::ArcWelder::arc_point_at_distance(position_start, position_end, arc_center, segment.is_ccw(),
                                                                             split_at_length);
    const float arc_length_val  = Geometry::ArcWelder::arc_length(position_start, position_end, arc_center, segment.is_ccw());
    const float t               = std::clamp(split_at_length / arc_length_val, 0.f, 1.f);

    const Vec4f position_middle_4d = Vec4f(position_middle.x(), position_middle.y(),
                                           Slic3r::lerp(segment.position_start.z(), segment.position_end.z(), t),
                                           Slic3r::lerp(segment.position_start.w(), segment.position_end.w(), t));

    const std::string first_part_gcode = emit_arc(segment.position_start, position_middle_4d, segment.ij_params, segment.is_ccw(),
                                                  use_relative_e_distances);

    const Vec2f       second_part_ij    = arc_center - position_middle;
    const std::string second_part_gcode = emit_arc(position_middle_4d, segment.position_end, second_part_ij, segment.is_ccw(),
                                                   use_relative_e_distances);

    return {first_part_gcode, second_part_gcode};
}






// Calculate a new feedrate when slowing down by time_stretch for segments faster than min_feedrate.
// Used by non-proportional slow down.
float new_feedrate_to_reach_time_stretch(
    std::vector<PerExtruderAdjustments*>::const_iterator it_begin, std::vector<PerExtruderAdjustments*>::const_iterator it_end, 
    float min_feedrate, float time_stretch, const AdjustableFeatureType additional_slowdown_features,size_t max_iter = 20)
{
	float new_feedrate = min_feedrate;
    for (size_t iter = 0; iter < max_iter; ++ iter) {
        double nomin = 0;
        double denom = time_stretch;
        float smallest_eligible_feedrate = std::numeric_limits<float>::infinity();
        for (auto it = it_begin; it != it_end; ++ it) {
			assert((*it)->slow_down_min_speed < min_feedrate + EPSILON);
			for (size_t i = 0; i < (*it)->n_lines_adjustable; ++i) {
				const CoolingLine &line = (*it)->lines[i];
                if (line.adjustable(additional_slowdown_features) && line.feedrate > min_feedrate) {
                    nomin += (double) line.adjustable_time * (double) line.feedrate;
                    denom += (double) line.adjustable_time;
                    smallest_eligible_feedrate = std::min(smallest_eligible_feedrate, line.feedrate);
                }
            }
        }
        assert(denom > 0);
        if (denom < 0)
            return min_feedrate;
        new_feedrate = (float)(nomin / denom);
        assert(new_feedrate > min_feedrate - EPSILON);
        if (new_feedrate < min_feedrate + EPSILON)
            goto finished;
        // The old second scan asked whether any eligible speed is below the
        // new threshold. Its minimum answers that without changing sum order.
        if (!(smallest_eligible_feedrate < new_feedrate))
            goto finished;
        min_feedrate = new_feedrate;
    }
    // Failed to find the new feedrate for the time_stretch.

finished:
    // Test whether the time_stretch was achieved.
#ifndef NDEBUG
    {
        float time_stretch_final = 0.f;
        for (auto it = it_begin; it != it_end; ++ it)
            time_stretch_final += (*it)->time_stretch_when_slowing_down_to_feedrate(new_feedrate, additional_slowdown_features);
        //assert(std::abs(time_stretch - time_stretch_final) < EPSILON);
    }
#endif /* NDEBUG */

	return new_feedrate;
}

std::string GCodeEditor::process_layer(std::string&&                        gcode,
                                       const size_t                         layer_id,
                                       std::vector<PerExtruderAdjustments>& per_extruder_adjustments,
                                       const std::vector<int>&              object_label,
                                       const bool                           flush,
                                       const bool                           spiral_vase,
                                       float&                               layer_end_z)
{
    m_zaa_interval.consume_gcode(gcode);
    if (flush)
        m_zaa_interval.finish_layer();

    if (layer_id == 0 && m_config.print_sequence == PrintSequence::ByObject && !s_forced_first_layer_z) {
        double target_z = m_config.initial_layer_print_height.value + m_config.z_offset.value;
        if (std::abs(target_z) < GCodeFormatter::XYZ_EPSILON)
            target_z = 0.2;
        s_last_nonzero_z = float(target_z);
        s_forced_z_value = float(target_z);
        s_force_z_on_next_xy_move = true;
        s_forced_first_layer_z = true;
    }

    // Cache the input G-code.
    if (m_gcode.empty())
        m_gcode = std::move(gcode);
    else
        m_gcode += gcode;

    std::string out;
    if (flush) {
        // This is either an object layer or the very last print layer. Calculate cool down over the collected support layers
        // and one object layer.
        // record parse gcode info to per_extruder_adjustments
        per_extruder_adjustments = this->parse_layer_gcode(m_gcode, m_current_pos, object_label, spiral_vase, layer_id > 0);
        out.swap(m_gcode);
        // This stage owns m_current_pos. Publish the final height with the
        // parsed layer before a subsequent layer replaces the position vector.
        layer_end_z = m_current_pos[AxisIdx::Z];
        m_gcode.clear();
    }
    return out;
}

// Parse the layer G-code for the moves, which could be adjusted.
// Return the list of parsed lines, bucketed by an extruder.
std::vector<PerExtruderAdjustments> GCodeEditor::parse_layer_gcode(
    const std::string& gcode, std::vector<float>& current_pos, const std::vector<int>& object_label, bool spiral_vase, bool join_z_smooth)
{
    std::vector<PerExtruderAdjustments> per_extruder_adjustments(m_extruder_ids.size());
    std::vector<size_t>                 map_extruder_to_per_extruder_adjustment(m_num_extruders, 0);
    for (size_t i = 0; i < m_extruder_ids.size(); ++ i) {
        PerExtruderAdjustments &adj         = per_extruder_adjustments[i];
        unsigned int            extruder_id = m_extruder_ids[i];
        adj.extruder_id               = extruder_id;
        adj.cooling_slow_down_enabled = m_config.slow_down_for_layer_cooling.get_at(extruder_id);
        adj.cooling_slowdown_logic    = CoolingSlowdownLogicType(m_config.cooling_slowdown_logic.get_at(extruder_id));
        adj.slow_down_layer_time      = float(m_config.slow_down_layer_time.get_at(extruder_id));
        adj.slow_down_min_speed       = float(m_config.slow_down_min_speed.get_at(extruder_id));
        adj.cooling_slowdown_non_slow_outer_wall = adj.cooling_slowdown_logic == CoolingSlowdownLogicType::NonSlowOuterWalls;
        adj.cooling_slowdown_smart_zone          = adj.cooling_slowdown_logic == CoolingSlowdownLogicType::SmartCoolingZones;
      
        const std::string filament_type = m_config.filament_type.get_at(extruder_id);
        if (adj.cooling_slowdown_logic == CoolingSlowdownLogicType::SmartCoolingZones) {
            if (filament_type == "PLA" || filament_type == "PETG" || filament_type == "ABS") {
                adj.cooling_slowdown_smart_zone = true;
            }
        }
        map_extruder_to_per_extruder_adjustment[extruder_id] = i;
    }

    unsigned int      current_extruder  = m_parse_gcode_extruder;
    PerExtruderAdjustments *adjustment  = &per_extruder_adjustments[map_extruder_to_per_extruder_adjustment[current_extruder]];
    ZaaIntervalTracker zaa_interval;
    const char       *line_start = gcode.c_str();
    const char       *line_end   = line_start;
    // Index of an existing CoolingLine of the current adjustment, which holds the feedrate setting command
    // for a sequence of extrusion moves.
    size_t            active_speed_modifier = size_t(-1);
    int         object_id             = -1;
    int         cooling_node_id       = -1;
    std::string object_id_string      = "; OBJECT_ID: ";
    std::string cooling_node_label    = "; COOLING_NODE: ";
    bool        append_wall_ptr       = false;
    bool        append_inner_wall_ptr = false;
    float       current_path_width    = 0.f;
    bool        execution_segment_seen = false;
    bool        execution_bed_contact = false;
    bool        floating_shell_slowdown = false;

    std::pair<int, int> node_pos;
    int                 line_idx = -1;
    std::string         sline;
    std::vector<float>  new_pos;
    for (; *line_start != 0; line_start = line_end) 
    {
        while (*line_end != '\n' && *line_end != 0)
            ++ line_end;
        // sline will not contain the trailing '\n'.
        sline.assign(line_start, line_end);
        const std::string_view marker_line = without_trailing_cr(sline);
        const ZaaIntervalMarker zaa_marker = zaa_interval.consume_line(sline);
        const bool zaa_protected = zaa_interval.inside() && zaa_marker == ZaaIntervalMarker::None;
        // CoolingLine will contain the trailing '\n'.
        if (*line_end == '\n')
            ++ line_end;
        CoolingLine line(0, line_start - gcode.c_str(), line_end - gcode.c_str());
        line.zaa_protected = zaa_protected;
        if (boost::starts_with(sline, "G0 "))
            line.type = CoolingLine::TYPE_G0;
        else if (boost::starts_with(sline, "G1 "))
            line.type = CoolingLine::TYPE_G1;
        else if (boost::starts_with(sline, "G92 "))
            line.type = CoolingLine::TYPE_G92;
        else if (boost::starts_with(sline, "G2 "))
            line.type = CoolingLine::TYPE_G2;
        else if (boost::starts_with(sline, "G3 "))
            line.type = CoolingLine::TYPE_G3;
        // BBS: parse object id & node id
        else if (boost::starts_with(sline, object_id_string)) {
            std::string sub = sline.substr(object_id_string.size());
            object_id       = std::stoi(sub);
        } else if (boost::starts_with(sline, cooling_node_label)) {
            std::string sub = sline.substr(cooling_node_label.size());
            cooling_node_id = std::stoi(sub);
        } else if (boost::starts_with(sline, ";WIDTH:")) {
            fast_float::from_chars(sline.data() + 7, sline.data() + sline.size(), current_path_width);
        // Preserve the legacy user-visible markers when processing custom G-code.
        } else if (marker_line == FloatingShellCooling::start || boost::starts_with(sline, "; Slow Down Start")) {
            floating_shell_slowdown = true;
            active_speed_modifier = size_t(-1);
        } else if (marker_line == FloatingShellCooling::end || boost::starts_with(sline, "; Slow Down End")) {
            floating_shell_slowdown = false;
        }

            if (line.type) {
                // G0, G1 or G92
                // Parse the G-code line.
                new_pos.assign(current_pos.begin(), current_pos.end());
                const char *c = sline.data() + 3;
            for (;;) {
                // Skip whitespaces.
                for (; *c == ' ' || *c == '\t'; ++ c);
                if (*c == 0 || *c == ';')
                    break;

                assert(is_decimal_separator_point()); // for atof
                //BBS: Parse the axis.
                size_t axis = (*c >= 'X' && *c <= 'Z') ? (*c - 'X') :
                              (*c == 'E')              ? AxisIdx::E :
                              (*c == 'F')              ? AxisIdx::F :
                              (*c >= 'I' && *c <= 'K') ? int(AxisIdx::I) + (*c - 'I') :
                              (*c == 'R')              ? AxisIdx::R :
                                                         size_t(-1);

                if (axis != size_t(-1)) {
                    fast_float::from_chars(&*(++c), sline.data() + sline.size(), new_pos[axis]);
                    if (axis == AxisIdx::F) {
                        // Convert mm/min to mm/sec.
                        new_pos[AxisIdx::F] /= 60.f;
                        if ((line.type & CoolingLine::TYPE_G92) == 0)
                            // This is G0 or G1 line and it sets the feedrate. This mark is used for reducing the duplicate F calls.
                            line.type |= CoolingLine::TYPE_HAS_F;
                    } else if (axis >= AxisIdx::I && axis <= AxisIdx::J) 
                        // BBS: get position of arc center
                        //new_pos[axis] += current_pos[axis - 5];
                        line.type |= CoolingLine::TYPE_G2G3_IJ;
                    else if (axis == AxisIdx::R)
                        line.type |= CoolingLine::TYPE_G2G3_R;
                    
                }
                // Skip this word.
                for (; *c != ' ' && *c != '\t' && *c != 0; ++ c);
            }
            // Preserve the parsed target inside an active ZAA interval. In particular, an exact
            // or near-zero Z is a real coordinate here, not the legacy "missing Z" sentinel.
            if (line.zaa_protected) {
                if (new_pos[AxisIdx::Z] > GCodeFormatter::XYZ_EPSILON)
                    s_last_nonzero_z = new_pos[AxisIdx::Z];
            } else if (std::abs(new_pos[AxisIdx::Z]) < GCodeFormatter::XYZ_EPSILON &&
                       s_last_nonzero_z > GCodeFormatter::XYZ_EPSILON) {
                new_pos[AxisIdx::Z] = s_last_nonzero_z;
            } else if (new_pos[AxisIdx::Z] > GCodeFormatter::XYZ_EPSILON) {
                s_last_nonzero_z = new_pos[AxisIdx::Z];
            }

            //// If G2 or G3, then either center of the arc or radius has to be defined.
            //assert(!(line.type & CoolingLine::TYPE_G2G3) || (line.type & (CoolingLine::TYPE_G2G3_IJ | CoolingLine::TYPE_G2G3_R)));
            //// Arc is defined either by IJ or by R, not by both.
            //assert(!((line.type & CoolingLine::TYPE_G2G3_IJ) && (line.type & CoolingLine::TYPE_G2G3_R)));

            bool external_perimeter = boost::contains(sline, ";_EXTERNAL_PERIMETER");
            bool wipe               = boost::contains(sline, ";_WIPE");
            auto internal_perimeter_it_range = boost::find_last(sline, ";_INTERNAL_PERIMETER");
            bool large_range		= boost::contains(sline, ";_LARGE_RANGE");

            record_wall_lines(append_inner_wall_ptr, line_idx, adjustment, node_pos);

            if (wipe)
                line.type |= CoolingLine::TYPE_WIPE;
            if (large_range)
                line.type |= CoolingLine::TYPE_LARGE_RANGE;
            
            // ORCA: Dont slowdown external perimeters for layer time feature
            // use the adjustment pointer to ensure the value for the current extruder (filament) is used.
            bool adjust_external = true;
            if (adjustment->cooling_slowdown_non_slow_outer_wall && external_perimeter)
                adjust_external = false;

            if (adjustment->cooling_slowdown_smart_zone && large_range)
                adjust_external = false;
            
            // ORCA: Dont slowdown external perimeters for layer time works by not marking the external perimeter as adjustable, 
            // hence the slowdown algorithm ignores it.
            if (boost::contains(sline, ";_EXTRUDE_SET_SPEED") && !wipe && adjust_external &&
                !(execution_segment_seen && execution_bed_contact)) {
                if (floating_shell_slowdown) {
                    // Keep the selected floating-shell speed; still strip the private speed marker.
                    line.type |= CoolingLine::TYPE_ADJUSTABLE_EMPTY;
                } else {
                    line.type |= CoolingLine::TYPE_ADJUSTABLE;
                    active_speed_modifier = adjustment->lines.size();
                }
            }

            record_wall_lines(append_wall_ptr, line_idx, adjustment, node_pos);

            if (external_perimeter) {
                line.type |= CoolingLine::TYPE_EXTERNAL_PERIMETER;
                line.perimeter_index = 0;
                if (line.type & CoolingLine::TYPE_ADJUSTABLE && join_z_smooth && !spiral_vase &&
                    !(execution_segment_seen && execution_bed_contact)) {
                    // BBS: collect outwall info
                    mark_node_pos(append_wall_ptr, line_idx, node_pos, object_label, cooling_node_id, object_id, adjustment);
                }
            } else if (!internal_perimeter_it_range.empty()) {
                uint16_t    perimetr_index = 0;
                const char* start_ptr      = sline.data() + std::distance(sline.begin(), internal_perimeter_it_range.end());
                const char* end_ptr        = sline.data() + sline.size();
                const auto  res            = std::from_chars(start_ptr, end_ptr, perimetr_index);
                if (res.ec == std::errc()) {
                    line.type |= perimetr_index == 1 ? CoolingLine::TYPE_FIRST_INTERNAL_PERIMETER : CoolingLine::TYPE_INTERNAL_PERIMETER;
                    line.perimeter_index = perimetr_index;
                }
            }

            if ((line.type & CoolingLine::TYPE_G92) == 0) {
                //BBS: G0, G1, G2, G3. Calculate the duration.
                if (m_config.use_relative_e_distances.value)
                    // Reset extruder accumulator.
                    current_pos[AxisIdx::E] = 0.f;
                float dif[4];
                for (size_t i = 0; i < 4; ++ i)
                    dif[i] = new_pos[i] - current_pos[i];
                float dxy2 = 0;
                if (line.type & CoolingLine::TYPE_G2) {
                    // Measure arc length.
                    if (line.type & CoolingLine::TYPE_G2G3_IJ) {
                        dxy2 = sqr(Geometry::ArcWelder::arc_length(Vec2d(current_pos[AxisIdx::X], current_pos[AxisIdx::Y]),
                                                                   Vec2d(new_pos[AxisIdx::X], new_pos[AxisIdx::Y]),
                                                                   Vec2d(current_pos[AxisIdx::X] + new_pos[AxisIdx::I],
                                                                         current_pos[AxisIdx::Y] + new_pos[AxisIdx::J]),
                                                                   line.type & CoolingLine::TYPE_G3));
                    } else if (line.type & CoolingLine::TYPE_G2G3_R) {
                        dxy2 = sqr(Geometry::ArcWelder::arc_length(Vec2d(current_pos[AxisIdx::X], current_pos[AxisIdx::Y]),
                                                                   Vec2d(new_pos[AxisIdx::X], new_pos[AxisIdx::Y]),
                                                                   double(new_pos[AxisIdx::R])));
                    } else
                        dxy2 = 0;
                } else
                    dxy2 = sqr(dif[AxisIdx::X]) + sqr(dif[AxisIdx::Y]);

                const bool is_adjustable = (line.type & CoolingLine::TYPE_ADJUSTABLE) || active_speed_modifier != size_t(-1);
                float      dxyz2         = dxy2 + sqr(dif[AxisIdx::Z]);
                if (dxyz2 > 0.f) {
                    // Movement in xyz, calculate time from the xyz Euclidian distance.
                    if (is_adjustable)
                    {
                        line.adjustable_length = sqrt(dxyz2);
                        line.non_adjustable_length = 0.f;
                    } else {
                        line.adjustable_length = 0.f;
                        line.non_adjustable_length = sqrt(dxyz2);
                    }
                } else if (std::abs(dif[AxisIdx::E]) > 0.f) {
                    // Movement in the extruder axis.
                    if (is_adjustable) {
                        line.adjustable_length     = std::abs(dif[AxisIdx::E]);
                        line.non_adjustable_length = 0.f;
                    } else {
                        line.adjustable_length     = 0.f;
                        line.non_adjustable_length = std::abs(dif[AxisIdx::E]);
                    }
                }
                line.feedrate = new_pos[AxisIdx::F];
                line.origin_feedrate = new_pos[AxisIdx::F];

                assert((line.type & CoolingLine::TYPE_ADJUSTABLE) == 0 || line.feedrate > 0.f);
                if (line.length() > 0 && line.feedrate > 0)
                {
                    if (is_adjustable) {
                        line.adjustable_time = line.length() / line.feedrate;
                        line.non_adjustable_time = 0.f;
                    } else {
                        line.adjustable_time = 0.f;
                        line.non_adjustable_time = line.length() / line.feedrate;
                    }
                    assert(line.time() > 0);
                }

                if (line.feedrate == 0)
                    line.adjustable_time = line.non_adjustable_time = 0;

                if (is_adjustable) {
                    assert(adjustment->slow_down_min_speed >= 0);
                    line.adjustable_time_max = (adjustment->slow_down_min_speed == 0.f) ?
                                                   FLT_MAX :
                                                   std::max(line.time(), line.length() / adjustment->slow_down_min_speed);
                } else {
                    line.adjustable_time_max = 0.f;
                }
                line.origin_time_max = line.time_max();

                // BBS: add G2 and G3 support
                if (active_speed_modifier < adjustment->lines.size() && ((line.type & CoolingLine::TYPE_G1) ||
                                                                         (line.type & CoolingLine::TYPE_G2) ||
                                                                         (line.type & CoolingLine::TYPE_G3))) {
                    // Inside the ";_EXTRUDE_SET_SPEED" blocks, there must not be a G1 Fxx entry.
                    assert((line.type & CoolingLine::TYPE_HAS_F) == 0);
                    CoolingLine &sm = adjustment->lines[active_speed_modifier];
                    assert(sm.feedrate > 0.f);
                    sm.adjustable_length   += line.adjustable_length;
                    sm.adjustable_time     += line.adjustable_time;
                    if (sm.adjustable_time_max != FLT_MAX) {
                        if (line.adjustable_time_max == FLT_MAX)
                            sm.adjustable_time_max = FLT_MAX;
                        else
                            sm.adjustable_time_max += line.adjustable_time_max;

                        sm.origin_time_max = sm.time_max();
                    }

                    const Vec4f current_pos_v = Vec4f(current_pos[AxisIdx::X], current_pos[AxisIdx::Y], current_pos[AxisIdx::Z],
                                                      current_pos[AxisIdx::E]);
                    const Vec4f new_pos_v     = Vec4f(new_pos[AxisIdx::X], new_pos[AxisIdx::Y], new_pos[AxisIdx::Z], new_pos[AxisIdx::E]);

                    if (line.type & CoolingLine::TYPE_G2G3_IJ) {
                        sm.move_segments.emplace_back(current_pos_v, new_pos_v, line.length(), line.line_start, line.line_end, line.type,
                                                      Vec2f(new_pos[AxisIdx::I], new_pos[AxisIdx::J]));
                    } else {
                        assert(line.type & CoolingLine::TYPE_G1);
                        sm.move_segments.emplace_back(current_pos_v, new_pos_v, line.length(), line.line_start, line.line_end, line.type);
                    }

                    // Don't store this line.
                    line.type = 0;
                }
            }
            current_pos.swap(new_pos);
            if (m_config.use_relative_e_distances.value && !m_config.z_direction_outwall_speed_continuous.value) {
                // Reset extruder accumulator.
                current_pos[AxisIdx::E] = 0.f;
            }
        } else if (boost::starts_with(sline, ";_K3_EXECUTION_SEGMENT ")) {
            std::istringstream marker(sline.substr(sizeof(";_K3_EXECUTION_SEGMENT ") - 1));
            int bed_contact = 0;
            std::string trailing;
            if (!(marker >> line.execution_filament >> line.execution_material_layer >> bed_contact) ||
                line.execution_material_layer < -1 || (bed_contact != 0 && bed_contact != 1) ||
                (marker >> trailing) || line.execution_filament != current_extruder)
                throw Slic3r::InvalidArgument("Invalid prepared-execution cooling marker or tool binding.");
            line.type = CoolingLine::TYPE_EXECUTION_SEGMENT;
            line.execution_bed_contact = bed_contact != 0;
            execution_segment_seen = true;
            execution_bed_contact = line.execution_bed_contact;
            active_speed_modifier = size_t(-1);
        } else if (boost::starts_with(sline, ";_EXTRUDE_END")) {
            line.type = CoolingLine::TYPE_EXTRUDE_END;
            if (active_speed_modifier != size_t(-1)) {
                assert(active_speed_modifier < adjustment->lines.size());
                CoolingLine& sm = adjustment->lines[active_speed_modifier];
                // There should be at least some extrusion move inside the adjustment block.
                // However if the block has no extrusion (which is wrong), fix it for the cooling buffer to work.
                // assert(sm.length() > 0);
                // assert(sm.time() > 0);
                if (sm.time() <= 0) {
                    // Likely a zero length extrusion, it should not be emitted, however the zero extrusions should not confuse firmware
                    // either. Prohibit time adjustment of a block of zero length extrusions by the cooling buffer.
                    sm.type &= ~CoolingLine::TYPE_ADJUSTABLE;
                    // But the start / end comment shall be removed.
                    sm.type |= CoolingLine::TYPE_ADJUSTABLE_EMPTY;
                }
            }
            active_speed_modifier = size_t(-1);
        } else if (boost::starts_with(sline, m_toolchange_prefix)) {
            unsigned int new_extruder = 0;
            auto ret = std::from_chars(sline.data() + m_toolchange_prefix.size(), sline.data() + sline.size(), new_extruder);
            if (std::errc::invalid_argument != ret.ec) {
                // Only change extruder in case the number is meaningful. User could provide an out-of-range index through custom gcodes -
                // those shall be ignored.
                if (new_extruder < map_extruder_to_per_extruder_adjustment.size()) {
                    if (new_extruder != current_extruder) {
                        // Switch the tool.
                        line.type        = CoolingLine::TYPE_SET_TOOL;
                        current_extruder = new_extruder;
                        adjustment       = &per_extruder_adjustments[map_extruder_to_per_extruder_adjustment[current_extruder]];
                    }
                } else {
                    // Only log the error in case of MM printer. Single extruder printers likely ignore any T anyway.
                    if (map_extruder_to_per_extruder_adjustment.size() > 1)
                        BOOST_LOG_TRIVIAL(error) << "CoolingBuffer encountered an invalid toolchange, maybe from a custom gcode: " << sline;
                }
            }
        } else if (boost::starts_with(sline, ";_OVERHANG_FAN_START")) {
            line.type = CoolingLine::TYPE_OVERHANG_FAN_START;
            line.overhang_fan_width = current_path_width;
        } else if (boost::starts_with(sline, ";_OVERHANG_FAN_END")) {
            line.type = CoolingLine::TYPE_OVERHANG_FAN_END;
            line.overhang_fan_width = current_path_width;
        } else if (boost::starts_with(sline, ";_SUPP_INTERFACE_FAN_START")) {
            line.type = CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START;
        } else if (boost::starts_with(sline, ";_SUPP_INTERFACE_FAN_END")) {
            line.type = CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_END;
        } else if (boost::starts_with(sline, "G4 ")) {
            // Parse the wait time.
            line.type = CoolingLine::TYPE_G4;
            size_t pos_S = sline.find('S', 3);
            size_t pos_P = sline.find('P', 3);
            bool   has_S = pos_S > 0;
            bool   has_P = pos_P > 0;
            assert(is_decimal_separator_point()); // for atof
           /* line.time = line.time_max = float(
                (pos_S > 0) ? atof(sline.c_str() + pos_S + 1) :
                (pos_P > 0) ? atof(sline.c_str() + pos_P + 1) * 0.001 : 0.);*/
            if (has_S || has_P) {
                // auto [pend, ec] =
                fast_float::from_chars(sline.data() + (has_S ? pos_S : pos_P) + 1, sline.data() + sline.size(), line.non_adjustable_time);
                if (has_P)
                    line.non_adjustable_time *= 0.001f;
            } else {
                line.non_adjustable_time = 0.f;
            }
            line.origin_time_max = line.time_max();

            line.adjustable_time     = 0.f;
            line.adjustable_time_max = 0.f;
        } else if (boost::starts_with(sline, ";_CUSTOM_FAN_CONTROL_BEGIN")) {
            line.type = CoolingLine::TYPE_CUSTOM_FAN_CONTROL_BEGIN;
        } else if (boost::starts_with(sline, ";_CUSTOM_FAN_CONTROL_END")) {
            line.type = CoolingLine::TYPE_CUSTOM_FAN_CONTROL_END;
        } else if (boost::starts_with(sline, ";_FORCE_RESUME_FAN_SPEED")) {
            line.type = CoolingLine::TYPE_FORCE_RESUME_FAN;
        } else if (boost::starts_with(sline, ";_FORCE_FAN_SPEED_ON_TOOL_CHANGE")) {
            line.type = CoolingLine::TYPE_FORCE_FAN_ON_TOOL_CHANGE;
        } else if (boost::starts_with(sline, ";_FORCE_FAN_SPEED_AFTER_TOOL_CHANGE")) {
            line.type = CoolingLine::TYPE_FORCE_FAN_AFTER_TOOL_CHANGE;
        }
        if (line.type != 0)
            adjustment->lines.emplace_back(std::move(line));
    }
    zaa_interval.finish_layer();
    m_parse_gcode_extruder = current_extruder;

    for (PerExtruderAdjustments& adj : per_extruder_adjustments) {
        const double perimeter_transition_distance = m_config.cooling_perimeter_transition_distance.get_at(m_current_extruder);
        if (adj.cooling_slowdown_logic == CoolingSlowdownLogicType::ConsistentSurface && perimeter_transition_distance >= 0.) {
            // Create non-adjustable segments for ConsistentSurface logic before sorting.
            adj.create_non_adjustable_segments(static_cast<float>(perimeter_transition_distance));
        }
    }

    return per_extruder_adjustments;
}

// Slow down an extruder range proportionally down to slow_down_layer_time.
// Return the total time for the complete layer.
static inline float extruder_range_slow_down_proportional(
    std::vector<PerExtruderAdjustments*>::iterator it_begin,
    std::vector<PerExtruderAdjustments*>::iterator it_end,
    // Elapsed time for the extruders already processed.
    float elapsed_time_total0,
    // Initial total elapsed time before slow down.
    float elapsed_time_before_slowdown,
    // Target time for the complete layer (all extruders applied).
    float slow_down_layer_time)
{
    // Total layer time after the slow down has been applied.
    float total_after_slowdown = elapsed_time_before_slowdown;
    // Now decide, whether the external perimeters shall be slowed down as well.
    float max_time_nep = elapsed_time_total0;
    for (auto it = it_begin; it != it_end; ++ it)
        max_time_nep += (*it)->maximum_time_after_slowdown(AdjustableFeatureType::None);
    if (max_time_nep > slow_down_layer_time) {
        // It is sufficient to slow down the non-external perimeter moves to reach the target layer time.
        // Slow down the non-external perimeters proportionally.
        float non_adjustable_time = elapsed_time_total0;
        for (auto it = it_begin; it != it_end; ++ it)
            non_adjustable_time += (*it)->non_adjustable_time(AdjustableFeatureType::None);
        // The following step is a linear programming task due to the minimum movement speeds of the print moves.
        // Run maximum 5 iterations until a good enough approximation is reached.
        for (size_t iter = 0; iter < 5; ++ iter) {
            float factor = (slow_down_layer_time - non_adjustable_time) / (total_after_slowdown - non_adjustable_time);
            assert(factor > 1.f);
            total_after_slowdown = elapsed_time_total0;
            for (auto it = it_begin; it != it_end; ++ it)
                total_after_slowdown += (*it)->slow_down_proportional(factor, AdjustableFeatureType::None);
            if (total_after_slowdown > 0.95f * slow_down_layer_time)
                break;
        }
    } else {
        // Slow down everything. First slow down the non-external perimeters to maximum.
        for (auto it = it_begin; it != it_end; ++ it)
            (*it)->slowdown_to_minimum_feedrate(AdjustableFeatureType::None);
        // Slow down the external perimeters proportionally.
        float non_adjustable_time = elapsed_time_total0;
        for (auto it = it_begin; it != it_end; ++ it)
            non_adjustable_time += (*it)->non_adjustable_time(AdjustableFeatureType::ExternalPerimeters | AdjustableFeatureType::FirstInternalPerimeters);
        for (size_t iter = 0; iter < 5; ++ iter) {
            float factor = (slow_down_layer_time - non_adjustable_time) / (total_after_slowdown - non_adjustable_time);
            assert(factor > 1.f);
            total_after_slowdown = elapsed_time_total0;
            for (auto it = it_begin; it != it_end; ++ it)
                total_after_slowdown += (*it)->slow_down_proportional(factor, AdjustableFeatureType::ExternalPerimeters | AdjustableFeatureType::FirstInternalPerimeters);
            if (total_after_slowdown > 0.95f * slow_down_layer_time)
                break;
        }
    }
    return total_after_slowdown;
}

// Slow down an extruder range to slow_down_layer_time.
// Return the total time for the complete layer.
static inline float extruder_range_slow_down_non_proportional(
    std::vector<PerExtruderAdjustments*>::iterator it_begin,
    std::vector<PerExtruderAdjustments*>::iterator it_end,
    float time_stretch,
    const AdjustableFeatureType                    additional_slowdown_features)
{
    // Slow down. Try to equalize the feedrates.
    std::vector<PerExtruderAdjustments*> by_min_print_speed(it_begin, it_end);
    // Find the next highest adjustable feedrate among the extruders.
    float feedrate = 0;
    for (PerExtruderAdjustments *adj : by_min_print_speed) {
        adj->idx_line_begin = 0;
        adj->idx_line_end   = 0;
        assert(adj->idx_line_begin < adj->n_lines_adjustable);
        if (adj->lines[adj->idx_line_begin].feedrate > feedrate)
            feedrate = adj->lines[adj->idx_line_begin].feedrate;
    }
    assert(feedrate > 0.f);
    // Sort by slow_down_min_speed, maximum speed first.
    std::sort(by_min_print_speed.begin(), by_min_print_speed.end(), 
        [](const PerExtruderAdjustments *p1, const PerExtruderAdjustments *p2){ return p1->slow_down_min_speed > p2->slow_down_min_speed; });
    // Slow down, fast moves first.
    for (;;) {
        // For each extruder, find the span of lines with a feedrate close to feedrate.
        for (PerExtruderAdjustments *adj : by_min_print_speed) {
            for (adj->idx_line_end = adj->idx_line_begin;
                adj->idx_line_end < adj->n_lines_adjustable && adj->lines[adj->idx_line_end].feedrate > feedrate - EPSILON;
                 ++ adj->idx_line_end) ;
        }
        // Find the next highest adjustable feedrate among the extruders.
        float feedrate_next = 0.f;
        for (PerExtruderAdjustments *adj : by_min_print_speed)
            if (adj->idx_line_end < adj->n_lines_adjustable && adj->lines[adj->idx_line_end].feedrate > feedrate_next)
                feedrate_next = adj->lines[adj->idx_line_end].feedrate;
        // Slow down, limited by max(feedrate_next, slow_down_min_speed).
        for (auto adj = by_min_print_speed.begin(); adj != by_min_print_speed.end();) {
            // Slow down at most by time_stretch.
            if ((*adj)->slow_down_min_speed == 0.f) {
                // All the adjustable speeds are now lowered to the same speed,
                // and the minimum speed is set to zero.
                float time_adjustable = 0.f;
                for (auto it = adj; it != by_min_print_speed.end(); ++ it)
                    time_adjustable += (*it)->adjustable_time(additional_slowdown_features);
                float rate = (time_adjustable + time_stretch) / time_adjustable;
                for (auto it = adj; it != by_min_print_speed.end(); ++ it)
                    (*it)->slow_down_proportional(rate, additional_slowdown_features);
                return 0.f;
            } else {
                float feedrate_limit = std::max(feedrate_next, (*adj)->slow_down_min_speed);
                bool  done           = false;
                float time_stretch_max = 0.f;
                for (auto it = adj; it != by_min_print_speed.end(); ++ it)
                    time_stretch_max += (*it)->time_stretch_when_slowing_down_to_feedrate(feedrate_limit, additional_slowdown_features);
                if (time_stretch_max >= time_stretch) {
                    feedrate_limit = new_feedrate_to_reach_time_stretch(adj, by_min_print_speed.end(), feedrate_limit, time_stretch, additional_slowdown_features, 20);
                    done = true;
                } else
                    time_stretch -= time_stretch_max;
                for (auto it = adj; it != by_min_print_speed.end(); ++ it)
                    (*it)->slow_down_to_feedrate(feedrate_limit, additional_slowdown_features);
                if (done)
                    return 0.f;
            }
            // Skip the other extruders with nearly the same slow_down_min_speed, as they have been processed already.
            auto next = adj;
            for (++ next; next != by_min_print_speed.end() && (*next)->slow_down_min_speed > (*adj)->slow_down_min_speed - EPSILON; ++ next);
            adj = next;
        }
        if (feedrate_next == 0.f)
            // There are no other extrusions available for slow down.
            break;
        for (PerExtruderAdjustments *adj : by_min_print_speed) {
            adj->idx_line_begin = adj->idx_line_end;
            feedrate = feedrate_next;
        }
    }
    return time_stretch;
}

// Calculate slow down for all the extruders.
float CoolingBuffer::calculate_layer_slowdown(std::vector<PerExtruderAdjustments> &per_extruder_adjustments)
{
    // Sort the extruders by an increasing slow_down_layer_time.
    // The layers with a lower slow_down_layer_time are slowed down
    // together with all the other layers with slow_down_layer_time above.
    std::vector<PerExtruderAdjustments*> by_slowdown_time;
    by_slowdown_time.reserve(per_extruder_adjustments.size());
    // Only insert entries, which are adjustable (have cooling enabled and non-zero stretchable time).
    // Collect total print time of non-adjustable extruders.
    float elapsed_time_total0 = 0.f;
    for (PerExtruderAdjustments &adj : per_extruder_adjustments) {
        // Curren total time for this extruder.
        adj.time_total  = adj.elapsed_time_total();
        // Maximum time for this extruder, when all extrusion moves are slowed down to min_extrusion_speed.
        adj.time_maximum = adj.maximum_time_after_slowdown(AdjustableFeatureType::ExternalPerimeters | AdjustableFeatureType::FirstInternalPerimeters);
        if (adj.cooling_slow_down_enabled && adj.lines.size() > 0) {
            by_slowdown_time.emplace_back(&adj);
            if (adj.cooling_slowdown_logic != CoolingSlowdownLogicType::Proportional)
                // sorts the lines, also sets adj.time_non_adjustable
                adj.sort_lines_by_decreasing_feedrate();
        } else
            elapsed_time_total0 += adj.elapsed_time_total();
    }
    std::sort(by_slowdown_time.begin(), by_slowdown_time.end(),
        [](const PerExtruderAdjustments *adj1, const PerExtruderAdjustments *adj2)
            { return adj1->slow_down_layer_time < adj2->slow_down_layer_time; });

    for (auto cur_begin = by_slowdown_time.begin(); cur_begin != by_slowdown_time.end(); ++ cur_begin) {
        PerExtruderAdjustments &adj = *(*cur_begin);
        // Calculate the current adjusted elapsed_time_total over the non-finalized extruders.
        float total = elapsed_time_total0;
        for (auto it = cur_begin; it != by_slowdown_time.end(); ++ it)
            total += (*it)->time_total;
        float slow_down_layer_time = adj.slow_down_layer_time * 1.001f;
        if (total > slow_down_layer_time) {
            // The current total time is above the minimum threshold of the rest of the extruders, don't adjust anything.
        } else {
            // Adjust this and all the following (higher m_config.slow_down_layer_time) extruders.
            // Sum maximum slow down time as if everything was slowed down including the external perimeters.
            float max_time = elapsed_time_total0;
            for (auto it = cur_begin; it != by_slowdown_time.end(); ++ it)
                max_time += (*it)->time_maximum;
            if (max_time > slow_down_layer_time) {
                /*if (m_cooling_logic_proportional)
                    extruder_range_slow_down_proportional(cur_begin, by_slowdown_time.end(), elapsed_time_total0, total, slow_down_layer_time);
                else
                    extruder_range_slow_down_non_proportional(cur_begin, by_slowdown_time.end(), slow_down_layer_time - total);*/
                if (adj.cooling_slowdown_logic == CoolingSlowdownLogicType::Proportional) {
                    extruder_range_slow_down_proportional(cur_begin, by_slowdown_time.end(), elapsed_time_total0, total,slow_down_layer_time);
                } else if (adj.cooling_slowdown_logic == CoolingSlowdownLogicType::ConsistentSurface) {
                    const float remaining_time_stretch = extruder_range_slow_down_non_proportional(cur_begin, by_slowdown_time.end(),slow_down_layer_time - total, AdjustableFeatureType::None);
                    if (remaining_time_stretch > 0.f) {
                        // We didn't achieve the requested time for the layer, so we allow a slowdown on the external and first internal perimeter.
                        extruder_range_slow_down_non_proportional(cur_begin, by_slowdown_time.end(), remaining_time_stretch,AdjustableFeatureType::ExternalPerimeters | AdjustableFeatureType::FirstInternalPerimeters);
                    }
                } else {
                    extruder_range_slow_down_non_proportional(cur_begin, by_slowdown_time.end(), slow_down_layer_time - total,AdjustableFeatureType::ExternalPerimeters | AdjustableFeatureType::FirstInternalPerimeters);
                }
            } else {
                // Slow down to maximum possible.
                for (auto it = cur_begin; it != by_slowdown_time.end(); ++ it)
                    (*it)->slowdown_to_minimum_feedrate(AdjustableFeatureType::ExternalPerimeters | AdjustableFeatureType::FirstInternalPerimeters);
            }
        }
        elapsed_time_total0 += adj.elapsed_time_total();
    }

    return elapsed_time_total0;
}

// Apply slow down over G-code lines stored in per_extruder_adjustments, enable fan if needed.
// Returns the adjusted G-code.
GCodeEditor::LayerRewritePlan GCodeEditor::prepare_layer_rewrite(
    const std::string& gcode, const std::vector<PerExtruderAdjustments>& adjustments, bool allow_parallel)
{
    LayerRewritePlan plan;
    if (gcode.empty())
        return plan;
    size_t count = 0;
    for (const auto& adj : adjustments)
        count += adj.lines.size();
    plan.lines.reserve(count);
    for (const auto& adj : adjustments)
        for (const auto& line : adj.lines)
            plan.lines.push_back(&line);
    std::sort(plan.lines.begin(), plan.lines.end(),
        [](const CoolingLine* a, const CoolingLine* b) { return a->line_start < b->line_start; });
    plan.disabled_markers = collect_disabled_overhang_fan_markers(plan.lines);
    // Each worker owns its sparse records and text arena. Line pointers are
    // read-only until all workers join; line_index always refers to plan.lines.
    const auto prepare_range = [&](size_t begin, size_t end, LayerRewritePlan& destination) {
        std::string comment_scratch;
        for (size_t i = begin; i < end; ++i) {
        const CoolingLine* line = plan.lines[i];
        if (!(line->type & (CoolingLine::TYPE_ADJUSTABLE | CoolingLine::TYPE_EXTERNAL_PERIMETER |
                           CoolingLine::TYPE_FIRST_INTERNAL_PERIMETER | CoolingLine::TYPE_WIPE | CoolingLine::TYPE_HAS_F)))
            continue;
        const std::string_view raw(gcode.data() + line->line_start, line->line_end - line->line_start);
        const size_t semicolon = raw.find(';');
        const size_t end = semicolon == std::string_view::npos ? line->line_end : line->line_start + semicolon;
        const size_t local_f = raw.find(" F", 2);
        if (local_f == std::string_view::npos)
            continue;
        const size_t f = line->line_start + local_f;
        if (f + 2 >= end)
            continue;
        if (!(line->type & CoolingLine::TYPE_EXTERNAL_PERIMETER) &&
            (line->type & (CoolingLine::TYPE_INTERNAL_PERIMETER | CoolingLine::TYPE_FIRST_INTERNAL_PERIMETER)) &&
            !line->perimeter_index.has_value())
            continue;
        destination.text.emplace_back();
        PreparedLineText& text = destination.text.back();
        text.line_index = i;
        text.payload_offset = destination.text_storage.size();
        text.comment_offset = end;
        text.feedrate_offset = f + 2;
        text.feedrate = line->slowdown ? int(floor(60. * line->feedrate + 0.5)) : atoi(gcode.c_str() + f + 2);
        if (line->slowdown) {
            char buffer[64];
            sprintf(buffer, "%d", text.feedrate);
            text.formatted_feedrate_size = static_cast<unsigned char>(std::strlen(buffer));
            destination.text_storage.append(buffer, text.formatted_feedrate_size);
        }
        if (end < line->line_end &&
            (line->type & (CoolingLine::TYPE_ADJUSTABLE | CoolingLine::TYPE_ADJUSTABLE_EMPTY |
             CoolingLine::TYPE_EXTERNAL_PERIMETER | CoolingLine::TYPE_INTERNAL_PERIMETER |
             CoolingLine::TYPE_FIRST_INTERNAL_PERIMETER | CoolingLine::TYPE_WIPE | CoolingLine::TYPE_LARGE_RANGE))) {
            comment_scratch.assign(gcode.data() + end, gcode.data() + line->line_end);
            std::string& comment = comment_scratch;
            boost::replace_all(comment, ";_EXTRUDE_SET_SPEED", "");
            if (line->type & CoolingLine::TYPE_EXTERNAL_PERIMETER)
                boost::replace_all(comment, ";_EXTERNAL_PERIMETER", "");
            else if (line->type & CoolingLine::TYPE_INTERNAL_PERIMETER || line->type & CoolingLine::TYPE_FIRST_INTERNAL_PERIMETER) {
                assert(line->perimeter_index.has_value());
                boost::replace_all(comment, ";_INTERNAL_PERIMETER" + std::to_string(*line->perimeter_index), "");
            }

            if (line->type & CoolingLine::TYPE_WIPE)
                boost::replace_all(comment, ";_WIPE", "");
            if (line->type & CoolingLine::TYPE_LARGE_RANGE)
                boost::replace_all(comment, ";_LARGE_RANGE", "");
            text.comment_size = comment.size();
            destination.text_storage.append(comment);
        } else if (end < line->line_end) {
            text.comment_size = line->line_end - end;
            destination.text_storage.append(gcode.data() + end, text.comment_size);
        }
        }
    };
    // Existing layer-parallel callers use the default false. Only the ordered
    // writer may fan out a large, otherwise unprepared block.
    constexpr size_t min_parallel_bytes = 512 * 1024;
    constexpr size_t min_parallel_lines = 8192;
    constexpr size_t lines_per_task = 4096;
    if (!allow_parallel || gcode.size() < min_parallel_bytes || plan.lines.size() < min_parallel_lines) {
        prepare_range(0, plan.lines.size(), plan);
    } else {
        const size_t task_count = std::min(size_t(8), plan.lines.size() / lines_per_task);
        const size_t chunk_size = (plan.lines.size() + task_count - 1) / task_count;
        std::vector<LayerRewritePlan> partial(task_count);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, task_count, 1),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t task = range.begin(); task != range.end(); ++task)
                    prepare_range(task * chunk_size,
                        std::min(plan.lines.size(), (task + 1) * chunk_size), partial[task]);
            });
        size_t record_count = 0;
        size_t byte_count = 0;
        for (const auto& part : partial) {
            record_count += part.text.size();
            byte_count += part.text_storage.size();
        }
        plan.text.reserve(record_count);
        plan.text_storage.reserve(byte_count);
        for (auto& part : partial) {
            const size_t base = plan.text_storage.size();
            for (PreparedLineText text : part.text) {
                text.payload_offset += base;
                plan.text.push_back(text);
            }
            plan.text_storage.append(part.text_storage);
        }
    }
    return plan;
}

std::string GCodeEditor::write_layer_gcode(
    // Source G-code for the current layer.
    const std::string                      &gcode,
    // ID of the current layer, used to disable fan for the first n layers.
    size_t                                  layer_id, 
    // Total time of this layer after slow down, used to control the fan.
    float                                   layer_time,
    // Per extruder list of G-code lines and their cool down attributes.
    std::vector<PerExtruderAdjustments>    &per_extruder_adjustments,
    // Final position captured by the parsing stage for this specific layer.
    float                                   layer_end_z,
    const LayerRewritePlan*                 prepared)
{
    if (gcode.empty())
        return gcode;

    std::optional<LayerRewritePlan> local_prepared;
    if (prepared == nullptr && gcode.size() >= 512 * 1024) {
        size_t line_count = 0;
        for (const auto& adjustment : per_extruder_adjustments)
            line_count += adjustment.lines.size();
        if (line_count >= 8192) {
            local_prepared.emplace(prepare_layer_rewrite(gcode, per_extruder_adjustments, true));
            prepared = &*local_prepared;
        }
    }

    // First sort the adjustment lines by of multiple extruders by their position in the source G-code.
    std::vector<const CoolingLine*> local_lines;
    if (prepared == nullptr) {
        size_t n_lines = 0;
        for (const PerExtruderAdjustments &adj : per_extruder_adjustments)
            n_lines += adj.lines.size();
        local_lines.reserve(n_lines);
        for (const PerExtruderAdjustments &adj : per_extruder_adjustments)
            for (const CoolingLine &line : adj.lines)
                local_lines.emplace_back(&line);
        std::sort(local_lines.begin(), local_lines.end(), [](const CoolingLine *ln1, const CoolingLine *ln2) { return ln1->line_start < ln2->line_start; } );
    }
    const auto& lines = prepared ? prepared->lines : local_lines;
    const auto local_disabled_markers = prepared ? std::unordered_set<const CoolingLine*>() : collect_disabled_overhang_fan_markers(lines);
    const auto& disabled_overhang_fan_markers = prepared ? prepared->disabled_markers : local_disabled_markers;
    const bool execution_cooling = std::any_of(lines.begin(), lines.end(), [](const CoolingLine *line) {
        return (line->type & CoolingLine::TYPE_EXECUTION_SEGMENT) != 0;
    });
    int execution_material_layer = -1;
    bool execution_bed_contact = false;
    bool execution_fans_allowed = true;
    // Second generate the adjusted G-code.
    std::string new_gcode;
    new_gcode.reserve(gcode.size() * 2);
    bool overhang_fan_control= false;
    int  overhang_fan_speed   = 0;
    bool supp_interface_fan_control= false;
    int  supp_interface_fan_speed = 0;

#define EXTRUDER_CONFIG(OPT) m_config.OPT.get_at(m_current_extruder)
    bool limit_height_fan = layer_end_z >= EXTRUDER_CONFIG(cool_cds_fan_start_at_height);

    const bool starts_in_custom_fan_control = m_custom_fan_control_depth != 0;
    bool need_set_cds_fan = false;
    auto change_extruder_set_fan = [this, layer_id, layer_time, &new_gcode, &overhang_fan_control, &overhang_fan_speed,
                                   &supp_interface_fan_control, &supp_interface_fan_speed, &limit_height_fan,
                                   &gcode, &lines, &disabled_overhang_fan_markers, execution_cooling,
                                   &execution_material_layer, &execution_bed_contact, &execution_fans_allowed]
                                  (bool immediately_apply, bool force_apply, bool check_layer_start = false) {

        float fan_min_speed = EXTRUDER_CONFIG(fan_min_speed);
        float fan_speed_new = EXTRUDER_CONFIG(reduce_fan_stop_start_freq) ? fan_min_speed : 0;
        //BBS
        int additional_fan_speed_new = EXTRUDER_CONFIG(additional_cooling_fan_speed);
        int close_fan_the_first_x_layers = EXTRUDER_CONFIG(close_fan_the_first_x_layers);
        // Is the fan speed ramp enabled?
        int full_fan_speed_layer = EXTRUDER_CONFIG(full_fan_speed_layer);
        supp_interface_fan_speed = EXTRUDER_CONFIG(support_material_interface_fan_speed);

        if (close_fan_the_first_x_layers <= 0 && full_fan_speed_layer > 0) {
            // When ramping up fan speed from close_fan_the_first_x_layers to full_fan_speed_layer, force close_fan_the_first_x_layers above zero,
            // so there will be a zero fan speed at least at the 1st layer.
            close_fan_the_first_x_layers = 1;
        }
        const int cooling_layer = !execution_cooling ? int(layer_id) : execution_bed_contact ? 0 :
            execution_material_layer >= 0 ? execution_material_layer :
            std::max(close_fan_the_first_x_layers, full_fan_speed_layer);
        execution_fans_allowed = cooling_layer >= close_fan_the_first_x_layers;
        if (execution_fans_allowed) {
            float   fan_max_speed             = EXTRUDER_CONFIG(fan_max_speed);
            float slow_down_layer_time = float(EXTRUDER_CONFIG(slow_down_layer_time));
            float fan_cooling_layer_time      = float(EXTRUDER_CONFIG(fan_cooling_layer_time));
            //BBS: always enable the fan speed interpolation according to layer time
            //if (EXTRUDER_CONFIG(cooling)) {
                if (layer_time < slow_down_layer_time) {


                    // Layer time very short. Enable the fan to a full throttle.
                    fan_speed_new = fan_max_speed;
                } else if (layer_time < fan_cooling_layer_time) {
                    // Layer time quite short. Enable the fan proportionally according to the current layer time.
                    assert(layer_time >= slow_down_layer_time);
                    double t = (layer_time - slow_down_layer_time) / (fan_cooling_layer_time - slow_down_layer_time);
                    fan_speed_new = int(floor(t * fan_min_speed + (1. - t) * fan_max_speed) + 0.5);
                }
            //}
            overhang_fan_speed   = EXTRUDER_CONFIG(overhang_fan_speed);
            if (cooling_layer >= close_fan_the_first_x_layers && cooling_layer < full_fan_speed_layer - 1) {
                // Ramp up the fan speed from close_fan_the_first_x_layers to full_fan_speed_layer.
                float factor = float(cooling_layer + 1 - close_fan_the_first_x_layers) / float(full_fan_speed_layer - close_fan_the_first_x_layers);
                fan_speed_new    = std::clamp(int(float(fan_speed_new) * factor + 0.5f), 0, 255);
                overhang_fan_speed = std::clamp(int(float(overhang_fan_speed) * factor + 0.5f), 0, 255);
            }
            supp_interface_fan_speed = EXTRUDER_CONFIG(support_material_interface_fan_speed);
            supp_interface_fan_control = supp_interface_fan_speed >= 0;

//#undef EXTRUDER_CONFIG
            overhang_fan_control= overhang_fan_speed > fan_speed_new;
        } else {
            overhang_fan_control= false;
            overhang_fan_speed   = 0;
            fan_speed_new      = 0;
            additional_fan_speed_new = 0;
            supp_interface_fan_control= false;
            supp_interface_fan_speed   = 0;
        }
        if (m_custom_fan_control_depth != 0 || m_custom_fan_snapshot.pending) {
            // Keep the automatic target up to date without overriding the
            // template or a resume request split across processed chunks.
            if (m_fan_speed != fan_speed_new)
                m_custom_fan_snapshot.target_changed = true;
            m_fan_speed = fan_speed_new;
            if (m_custom_fan_snapshot.pending && m_custom_fan_snapshot.target_changed)
                m_current_fan_speed = m_fan_speed;
            if (!EXTRUDER_CONFIG(enable_special_area_additional_cooling_fan) && limit_height_fan)
                m_additional_fan_speed = additional_fan_speed_new;
            return;
        }
        const LayerStartFan initial_fan = check_layer_start ?
            layer_start_fan(gcode, lines, disabled_overhang_fan_markers, m_config.use_relative_e_distances.value,
                            overhang_fan_control, supp_interface_fan_control) : LayerStartFan::Normal;
        const bool defer_part_fan = initial_fan != LayerStartFan::Normal;
        if (defer_part_fan) {
            // Keep the normal target for leaving the special region without changing the applied speed.
            // The existing marker handler owns the override value, priority and output position.
            m_fan_speed = fan_speed_new;
        } else if (fan_speed_new != m_fan_speed || (force_apply && immediately_apply)) {
            m_fan_speed = fan_speed_new;
            m_current_fan_speed = fan_speed_new;
            if (immediately_apply) {
                std::string command = GCodeWriter::set_fan(m_config.gcode_flavor, m_fan_speed);
                if (force_apply && FanMover::enabled(m_config, execution_cooling))
                    command.insert(command.find('\n'), FanMover::toolchange_fan_marker);
                new_gcode += command;
            }
        }
        if (!defer_part_fan && m_fan_speed != m_current_fan_speed)
        {
            m_current_fan_speed = m_fan_speed;
            new_gcode += GCodeWriter::set_fan(m_config.gcode_flavor,m_fan_speed);
           
        }
        //BBS
        if (execution_cooling && !limit_height_fan)
            additional_fan_speed_new = 0;
        if (execution_cooling && execution_fans_allowed && limit_height_fan &&
            EXTRUDER_CONFIG(enable_special_area_additional_cooling_fan) && m_additional_fan_count > 0)
            additional_fan_speed_new = EXTRUDER_CONFIG(cool_special_cds_fan_speed);
        if ((!EXTRUDER_CONFIG(enable_special_area_additional_cooling_fan) && limit_height_fan) || execution_cooling)
        {
            if (additional_fan_speed_new != m_additional_fan_speed) {
                m_additional_fan_speed = additional_fan_speed_new;
                if (immediately_apply && m_config.auxiliary_fan.value)
                    new_gcode += GCodeWriter::set_additional_fan(m_additional_fan_speed);
            } else if (force_apply && immediately_apply && m_config.auxiliary_fan.value) {
                new_gcode += GCodeWriter::set_additional_fan(m_additional_fan_speed);
            }
        } else if (force_apply && immediately_apply && m_additional_fan_speed != -1 && m_config.auxiliary_fan.value && limit_height_fan) {
            // Special-area auxiliary fan control owns the target value. Re-apply its current state without replacing it
            // with the new filament's normal auxiliary fan setting.
            new_gcode += GCodeWriter::set_additional_fan(m_additional_fan_speed);
        }
    };

    const char         *pos               = gcode.c_str();
    int                 current_feedrate  = 0;
    // Prepared segments apply their own material phase at their exact boundary.
    if (!execution_cooling)
        change_extruder_set_fan(true, false, true);

    // Orca: Reduce set fan commands by deferring the GCodeWriter::set_fan calls. Inspired by SuperSlicer
    // define fan_speed_change_requests and initialize it with all possible types fan speed change requests
    std::unordered_map<int, bool> fan_speed_change_requests = {{CoolingLine::TYPE_OVERHANG_FAN_START, false},
                                                               {CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START, false},
                                                               {CoolingLine::TYPE_FORCE_RESUME_FAN, false},
                                                               {CoolingLine::TYPE_OVERHANG_FAN_END,false }};
    if (m_custom_fan_snapshot.pending && (!m_custom_fan_snapshot.target_changed || m_custom_fan_snapshot.region_changed)) {
        fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START] = m_custom_fan_snapshot.overhang;
        fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START] = m_custom_fan_snapshot.support_interface;
    }
    bool need_set_fan = false;
    bool force_fan_on_next_toolchange = false;
    bool force_fan_at_execution_segment = false;
    bool execution_segment_ready = false;
    bool have_type_overhang = false;
    bool execution_group_overhang = false;
    const CoolingLine* line_waiting_for_split = nullptr;
    size_t prepared_text_index = 0;
    std::string comment_scratch;
    for (auto line_it = lines.begin(); line_it != lines.end(); ++line_it) {
        const CoolingLine *line = *line_it;
        const size_t line_index = size_t(line_it - lines.begin());
        const PreparedLineText* text = nullptr;
        if (prepared && prepared_text_index < prepared->text.size() &&
            prepared->text[prepared_text_index].line_index == line_index)
            text = &prepared->text[prepared_text_index++];
        const char *line_start  = gcode.c_str() + line->line_start;
        const char *line_end    = gcode.c_str() + line->line_end;
        if (line_start > pos) {
            if (line_waiting_for_split != nullptr && line_waiting_for_split->move_segments.front().line_start == (pos - gcode.c_str()) &&
                line_waiting_for_split->move_segments.back().line_end == line->line_start) {
                assert(!line_waiting_for_split->move_segments.empty());

                // We need to split CoolingLine into two parts with different feedrates.
                const float segments_total_length    = std::accumulate(line_waiting_for_split->move_segments.begin(),
                                                                       line_waiting_for_split->move_segments.end(), 0.f,
                                                                       [](float sum, const GCodeMoveSegment& segment) {
                                                                        return sum + segment.length;
                                                                    });
                const float split_segments_at_length = segments_total_length - line_waiting_for_split->non_adjustable_length;

                float accumulated_length = 0.f;
                auto  segment_it         = line_waiting_for_split->move_segments.cbegin();
                for (; segment_it != line_waiting_for_split->move_segments.cend() &&
                       accumulated_length + segment_it->length <= split_segments_at_length;
                     ++segment_it) {
                    new_gcode.append(gcode.c_str() + segment_it->line_start, segment_it->line_end - segment_it->line_start);
                    accumulated_length += segment_it->length;
                }

                if (segment_it != line_waiting_for_split->move_segments.cend()) {
                    const GCodeMoveSegment& segment         = *segment_it;
                    const float             split_at_length = split_segments_at_length - accumulated_length;

                    if (split_at_length >= segment.length - SEGMENT_SPLIT_EPSILON) {
                        new_gcode.append(gcode.c_str() + segment_it->line_start, segment_it->line_end - segment_it->line_start);
                        ++segment_it;

                        if (segment_it != line_waiting_for_split->move_segments.cend()) {
                            new_gcode.append(emit_feedrate(line_waiting_for_split->origin_feedrate));
                        }
                    } else if (split_at_length <= SEGMENT_SPLIT_EPSILON) {
                        new_gcode.append(emit_feedrate(line_waiting_for_split->origin_feedrate));
                        new_gcode.append(gcode.c_str() + segment_it->line_start, segment_it->line_end - segment_it->line_start);
                        ++segment_it;
                    } else {
                        const std::pair<std::string, std::string> segment_parts =
                            segment.is_arc() ? split_arc_segment(segment, split_at_length, m_config.use_relative_e_distances) :
                                               split_linear_segment(segment, split_at_length, m_config.use_relative_e_distances);
                        new_gcode += segment_parts.first;

                        // Change the feedrate for the second part.
                        new_gcode.append(emit_feedrate(line_waiting_for_split->origin_feedrate));

                        new_gcode += segment_parts.second;

                        ++segment_it;
                    }
                }

                for (; segment_it != line_waiting_for_split->move_segments.end(); ++segment_it) {
                    new_gcode.append(gcode.c_str() + segment_it->line_start, segment_it->line_end - segment_it->line_start);
                }

                line_waiting_for_split = nullptr;
            } else {
                new_gcode.append(pos, line_start - pos);
            }
        }

        if (line->type & CoolingLine::TYPE_EXECUTION_SEGMENT) {
            if (line->execution_filament != m_current_extruder)
                throw Slic3r::InvalidArgument("Prepared-execution fan marker does not match the active tool.");
            // FanMover consumes this barrier after it has flushed earlier paths.
            new_gcode.append(line_start, line_end - line_start);
            execution_material_layer = line->execution_material_layer;
            execution_bed_contact = line->execution_bed_contact;
            limit_height_fan = layer_end_z >= EXTRUDER_CONFIG(cool_cds_fan_start_at_height);
            for (auto &request : fan_speed_change_requests) request.second = false;
            need_set_fan = false;
            have_type_overhang = false;
            change_extruder_set_fan(true, force_fan_at_execution_segment);
            force_fan_at_execution_segment = false;
            execution_segment_ready = true;
            // The final fan stage consumes the retained boundary marker.
        } else if (line->type & CoolingLine::TYPE_CUSTOM_FAN_CONTROL_BEGIN) {
            if (m_custom_fan_control_depth++ == 0) {
                m_custom_fan_snapshot = {};
                m_custom_fan_snapshot.speed = m_current_fan_speed;
                m_custom_fan_snapshot.overhang = fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START];
                m_custom_fan_snapshot.support_interface = fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START];
            }
            for (auto& request : fan_speed_change_requests)
                request.second = false;
            need_set_fan = false;
            need_set_cds_fan = false;
            force_fan_on_next_toolchange = false;
            new_gcode.append(line_start, line_end - line_start);
        } else if (line->type & CoolingLine::TYPE_CUSTOM_FAN_CONTROL_END) {
            if (m_custom_fan_control_depth != 0 && --m_custom_fan_control_depth == 0) {
                // A temporary operation restores its entry state. A changed
                // printing target takes precedence at the generated resume.
                m_custom_fan_snapshot.pending = true;
                m_current_fan_speed = m_custom_fan_snapshot.target_changed ?
                    m_fan_speed : m_custom_fan_snapshot.speed;
                for (auto& request : fan_speed_change_requests)
                    request.second = false;
                if (!m_custom_fan_snapshot.target_changed) {
                    fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START] = m_custom_fan_snapshot.overhang;
                    fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START] = m_custom_fan_snapshot.support_interface;
                }
                need_set_fan = false;
                need_set_cds_fan = false;
            }
            new_gcode.append(line_start, line_end - line_start);
        } else if (m_custom_fan_control_depth != 0 &&
                   (line->type & (automatic_fan_marker_types | forced_fan_marker_types))) {
            // Consume automatic requests inside the block; keep user M106 text.
        } else if (!disabled_overhang_fan_markers.empty() && disabled_overhang_fan_markers.find(line) != disabled_overhang_fan_markers.end() &&
                   !((line->type & CoolingLine::TYPE_OVERHANG_FAN_END) && m_custom_fan_snapshot.overhang &&
                     fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START])) {
            // A custom boundary prevents merging, but the resumed region still
            // needs its first END even though the collector sees an orphan.
        } else if (line->type & CoolingLine::TYPE_SET_TOOL) {
            const bool force_apply_fan = force_fan_on_next_toolchange;
            force_fan_on_next_toolchange = false;
            unsigned int new_extruder = 0;
            auto ret = std::from_chars(line_start + m_toolchange_prefix.size(), line_end, new_extruder);
            if (std::errc::invalid_argument != ret.ec) {
                if (new_extruder != m_current_extruder) {
                    if (m_custom_fan_control_depth != 0)
                        m_custom_fan_snapshot.target_changed = true;
                    else
                        m_custom_fan_snapshot.pending = false;
                    m_current_extruder = new_extruder;
                    if (execution_cooling) {
                        execution_segment_ready = false;
                        m_additional_fan_count = 0;
                        execution_group_overhang = false;
                    }
                    if (!execution_cooling)
                        change_extruder_set_fan(true, force_apply_fan);
                } else if (force_apply_fan && !execution_cooling) {
                    change_extruder_set_fan(true, true);
                }
                if (execution_cooling)
                    force_fan_at_execution_segment |= force_apply_fan;
            }
            new_gcode.append(line_start, line_end - line_start);
        } else if (line->type & CoolingLine::TYPE_OVERHANG_FAN_START) {
            if (m_custom_fan_snapshot.pending)
                m_custom_fan_snapshot.region_changed = true;
            else
                m_custom_fan_snapshot.overhang = false;
            have_type_overhang = true;
            if (execution_cooling && execution_fans_allowed) {
                execution_group_overhang = true;
                m_additional_fan_count = MAX_ADDITIONAL_LAYES;
            }
            if (overhang_fan_control && !fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START]) {
                need_set_fan = true;
                fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START] = true;
                fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_END]   = false;
           }
        } else if (line->type & CoolingLine::TYPE_OVERHANG_FAN_END) {
            if (m_custom_fan_snapshot.pending)
                m_custom_fan_snapshot.region_changed = true;
            m_custom_fan_snapshot.overhang = false;
            if (overhang_fan_control && fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START]) {
                fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START] = false;
            }
            fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_END] = true;
            need_set_fan = true;
        } else if (line->type & CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START) {
            if (m_custom_fan_snapshot.pending)
                m_custom_fan_snapshot.region_changed = true;
            if (supp_interface_fan_control && !fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START]) {
                fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START] = true;
                need_set_fan = true;
            }
        } else if (line->type & CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_END && fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START]) {
            if (m_custom_fan_snapshot.pending)
                m_custom_fan_snapshot.region_changed = true;
            if (supp_interface_fan_control) {
                fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START] = false;
            }
            need_set_fan = true;
        } else if (line->type & CoolingLine::TYPE_FORCE_RESUME_FAN) {
            if (execution_cooling && !execution_segment_ready) {
                force_fan_at_execution_segment = true;
            } else {
            // check if any fan speed change request is active
            if (m_fan_speed != -1 /*&& !std::any_of(fan_speed_change_requests.begin(), fan_speed_change_requests.end(), [](const std::pair<int, bool>& p) { return p.second; })*/){
                fan_speed_change_requests[CoolingLine::TYPE_FORCE_RESUME_FAN] = true;
                need_set_fan = true;
            }
            if (m_additional_fan_speed != -1 && m_config.auxiliary_fan.value && limit_height_fan)
                new_gcode += GCodeWriter::set_additional_fan(m_additional_fan_speed);
            }
        } else if (line->type & CoolingLine::TYPE_FORCE_FAN_ON_TOOL_CHANGE) {
            // M106 controls a global fan. Do not restore the previous filament immediately before Tn;
            // force the target filament's state when the tool change marker is consumed instead.
            m_custom_fan_snapshot.pending = false;
            force_fan_on_next_toolchange = true;
        } else if (line->type & CoolingLine::TYPE_FORCE_FAN_AFTER_TOOL_CHANGE) {
            // The retained T already selected the incoming filament. Force its
            // target here so FanMover keeps even an unchanged speed after T.
            m_custom_fan_snapshot.pending = false;
            if (execution_cooling && !execution_segment_ready)
                force_fan_at_execution_segment = true;
            else
                change_extruder_set_fan(true, true);
        } else if (line->type & CoolingLine::TYPE_EXTRUDE_END) {
            // Just remove this comment.
        } else if (line->type & (CoolingLine::TYPE_ADJUSTABLE | CoolingLine::TYPE_EXTERNAL_PERIMETER | CoolingLine::TYPE_FIRST_INTERNAL_PERIMETER | CoolingLine::TYPE_WIPE | CoolingLine::TYPE_HAS_F)) {
            // Find the start of a comment, or roll to the end of line.
            const char *end = text ? gcode.c_str() + text->comment_offset : line_start;
            if (!text)
                for (; end < line_end && *end != ';'; ++ end);
            // Find the 'F' word.
            const char *fpos            = text ? gcode.c_str() + text->feedrate_offset : strstr(line_start + 2, " F") + 2;
            int         new_feedrate    = current_feedrate;
            // Modify the F word of the current G-code line.
            bool        modify          = false;
            // Remove the F word from the current G-code line.
            bool        remove          = false;
            assert(fpos != nullptr);
            new_feedrate = text ? text->feedrate : (line->slowdown ? int(floor(60. * line->feedrate + 0.5)) : atoi(fpos));
            // M5001 can change both position and feedrate without updating our
            // motion state. Never deduplicate the absolute return after a shot.
            if (end < line_end && without_trailing_cr(std::string_view(end, line_end - end - 1)) == FanMover::timelapse_return_marker) {
                new_gcode.append(line_start, end - line_start);
                if (FanMover::enabled(m_config, execution_cooling))
                    new_gcode += FanMover::timelapse_return_marker;
                new_gcode += '\n';
                current_feedrate = new_feedrate;
                end = line_end;
            } else if (new_feedrate == current_feedrate) {
                // No need to change the F value.
                // A custom tool-change may use an E mode different from the
                // global profile. The editor's estimated zero length cannot
                // prove that an explicit E command is physically empty (two
                // equal relative E values are two real purge moves). Preserve
                // every extrusion-axis command; remove only its redundant F.
                const bool has_extrusion_axis = std::find(line_start + 2, end, 'E') != end;
                if (!has_extrusion_axis &&
                    ((line->type & (CoolingLine::TYPE_ADJUSTABLE | CoolingLine::TYPE_EXTERNAL_PERIMETER | CoolingLine::TYPE_FIRST_INTERNAL_PERIMETER | CoolingLine::TYPE_WIPE)) ||
                     line->length() == 0.))
                    // Feedrate does not change and this line does not move the print head. Skip the complete G-code line including the G-code comment.
                    end = line_end;
                else
                    // Remove the feedrate from the G0/G1 line. The G-code line may become empty!
                    remove = true;
            } else if (line->slowdown) {
                // The F value will be overwritten.
                modify = true;
            } else {
                // The F value is different from current_feedrate, but not slowed down, thus the G-code line will not be modified.
                // Emit the line without the comment.
                new_gcode.append(line_start, end - line_start);
                current_feedrate = new_feedrate;
            }
            if (modify || remove) {
                if (modify) {
                    // Replace the feedrate.
                    new_gcode.append(line_start, fpos - line_start);
                    current_feedrate = new_feedrate;
                    if (text) {
                        new_gcode.append(prepared->text_storage.data() + text->payload_offset,
                                         text->formatted_feedrate_size);
                    } else {
                        char buf[64];
                        sprintf(buf, "%d", int(current_feedrate));
                        new_gcode += buf;
                    }
                } else {
                    // Remove the feedrate word.
                    const char *f = fpos;
                    // Roll the pointer before the 'F' word.
                    for (f -= 2; f > line_start && (*f == ' ' || *f == '\t'); -- f);

                    if ((f - line_start == 1) && *line_start == 'G' && (*f == '1' || *f == '0')) {
                        // BBS: only remain "G1" or "G0" of this line after remove 'F' part, don't save
                    } else {
                        // Append up to the F word, without the trailing whitespace.
                        new_gcode.append(line_start, f - line_start + 1);
                    }
                }
                // Skip the non-whitespaces of the F parameter up the comment or end of line.
                for (; fpos != end && *fpos != ' ' && *fpos != ';' && *fpos != '\n'; ++ fpos);
                // Append the rest of the line without the comment.
                if (fpos < end)
                    // The G-code line is not empty yet. Emit the rest of it.
                    new_gcode.append(fpos, end - fpos);
                else if (remove && new_gcode == "G1") {
                    // The G-code line only contained the F word, now it is empty. Remove it completely including the comments.
                    new_gcode.resize(new_gcode.size() - 2);
                    end = line_end;
                }
            }
            // Process the rest of the line.
            if (end < line_end) {
                if (text) {
                    new_gcode.append(prepared->text_storage.data() + text->payload_offset + text->formatted_feedrate_size,
                                     text->comment_size);
                } else if (line->type & (CoolingLine::TYPE_ADJUSTABLE | CoolingLine::TYPE_ADJUSTABLE_EMPTY | CoolingLine::TYPE_EXTERNAL_PERIMETER | CoolingLine::TYPE_INTERNAL_PERIMETER | CoolingLine::TYPE_FIRST_INTERNAL_PERIMETER |
                                  CoolingLine::TYPE_WIPE | CoolingLine::TYPE_LARGE_RANGE)) {
                    // Process comments, remove ";_EXTRUDE_SET_SPEED", ";_EXTERNAL_PERIMETER", ";_WIPE"
                    comment_scratch.assign(end, line_end);
                    std::string& comment = comment_scratch;
                    boost::replace_all(comment, ";_EXTRUDE_SET_SPEED", "");
                    if (line->type & CoolingLine::TYPE_EXTERNAL_PERIMETER)
                        boost::replace_all(comment, ";_EXTERNAL_PERIMETER", "");
                    else if (line->type & CoolingLine::TYPE_INTERNAL_PERIMETER || line->type & CoolingLine::TYPE_FIRST_INTERNAL_PERIMETER) {
                        assert(line->perimeter_index.has_value());
                        boost::replace_all(comment, ";_INTERNAL_PERIMETER" + std::to_string(*line->perimeter_index), "");
                    }

                    if (line->type & CoolingLine::TYPE_WIPE)
                        boost::replace_all(comment, ";_WIPE", "");
                    if (line->type & CoolingLine::TYPE_LARGE_RANGE)
                        boost::replace_all(comment, ";_LARGE_RANGE", "");
                    new_gcode += comment;
                } else {
                    // Just attach the rest of the source line.
                    new_gcode.append(end, line_end - end);
                }
            }

            if (line->slowdown && !line->move_segments.empty() && line->non_adjustable_length > 0.f) {
                assert(!line->zaa_protected);
                assert(line_waiting_for_split == nullptr);
                line_waiting_for_split = line;
            }

        } else {
            new_gcode.append(line_start, line_end - line_start);
        }


        if (m_custom_fan_control_depth == 0 && EXTRUDER_CONFIG(enable_special_area_additional_cooling_fan) &&
            (!execution_cooling || execution_fans_allowed))
        {
            if (have_type_overhang && limit_height_fan)
            {
                float cool_special_cds_fan_speed = EXTRUDER_CONFIG(cool_special_cds_fan_speed);
                if (cool_special_cds_fan_speed != m_additional_fan_speed) {
                    m_additional_fan_speed = cool_special_cds_fan_speed;
                    if (m_config.auxiliary_fan.value)
                    {
                        need_set_cds_fan = true;
                    }
                }
            }
        }

        if (execution_cooling && need_set_cds_fan) {
            // A later segment must not prepend its fan setting over a bed path.
            new_gcode += GCodeWriter::set_additional_fan(m_additional_fan_speed);
            need_set_cds_fan = false;
        }
        if (m_custom_fan_snapshot.pending && m_custom_fan_snapshot.region_changed) {
            // END, a new region request and FORCE_RESUME may arrive in different
            // chunks. Carry the new request forward, not the old entry override.
            m_custom_fan_snapshot.overhang = fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START];
            m_custom_fan_snapshot.support_interface = fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START];
        }

        // Adjacent automatic fan markers belong to the same path transition. Resolve
        // their combined state before emitting, without crossing any G-code command.
        const auto next_line = std::next(line_it);
        const bool next_is_fan_marker = next_line != lines.end() && line->line_end == (*next_line)->line_start &&
            ((*next_line)->type & (automatic_fan_marker_types |
                (m_custom_fan_snapshot.pending ? CoolingLine::TYPE_FORCE_RESUME_FAN : 0)));
        if (m_custom_fan_control_depth == 0 && need_set_fan &&
            (!next_is_fan_marker || (fan_speed_change_requests[CoolingLine::TYPE_FORCE_RESUME_FAN] && !m_custom_fan_snapshot.pending))) {
            if (fan_speed_change_requests[CoolingLine::TYPE_FORCE_RESUME_FAN] && m_current_fan_speed != -1)
            {
                if (m_custom_fan_snapshot.pending && m_custom_fan_snapshot.region_changed) {
                    m_current_fan_speed = fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START] ?
                        overhang_fan_speed : fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START] ?
                        supp_interface_fan_speed : m_fan_speed;
                }
                std::string resume = GCodeWriter::set_fan(m_config.gcode_flavor, m_current_fan_speed);
                if (m_custom_fan_snapshot.pending && !m_custom_fan_snapshot.target_changed &&
                    !m_custom_fan_snapshot.region_changed) {
                    // Executable fallback when FanMover is disabled. Both output
                    // stages replace it with their exact entry fan command.
                    resume.insert(resume.find('\n'), " ;_CUSTOM_FAN_RESTORE");
                }
                new_gcode += resume;
                m_custom_fan_snapshot.pending = false;
                fan_speed_change_requests[CoolingLine::TYPE_FORCE_RESUME_FAN] = false;
            }
            else if(fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START])
            {
                new_gcode += GCodeWriter::set_fan(m_config.gcode_flavor, overhang_fan_speed);
                m_current_fan_speed = overhang_fan_speed;
            }
            else if (fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START]){
                new_gcode += GCodeWriter::set_fan(m_config.gcode_flavor, supp_interface_fan_speed);
                m_current_fan_speed = supp_interface_fan_speed;
            }
            else if (fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_END]) {
                new_gcode += GCodeWriter::set_fan(m_config.gcode_flavor, m_fan_speed);
                m_current_fan_speed = m_fan_speed;
            }
            else {
                new_gcode += GCodeWriter::set_fan(m_config.gcode_flavor, m_fan_speed);
                m_current_fan_speed = m_fan_speed;
            }
            need_set_fan = false;
        }
        pos = line_end;
    }
    const char *gcode_end = gcode.c_str() + gcode.size();
    if (pos < gcode_end)
        new_gcode.append(pos, gcode_end - pos);

    if (m_custom_fan_control_depth == 0 && EXTRUDER_CONFIG(enable_special_area_additional_cooling_fan) &&
        (!execution_cooling || execution_fans_allowed))
    {
        if (execution_cooling ? execution_group_overhang : have_type_overhang)
        {
            m_additional_fan_count = MAX_ADDITIONAL_LAYES;
        }
        else
        {
            m_additional_fan_count >= 0 ? m_additional_fan_count-- : 0;

            if (m_additional_fan_count <= 0 && limit_height_fan)
            {
                int additional_fan_speed_new = EXTRUDER_CONFIG(additional_cooling_fan_speed);
                if (additional_fan_speed_new != m_additional_fan_speed) {
                    m_additional_fan_speed = additional_fan_speed_new;
                    if (m_config.auxiliary_fan.value)
                    {
                        need_set_cds_fan = true;
                    }
                }
            }
        }
    }

    if (m_custom_fan_control_depth == 0 && need_set_cds_fan)
    {
        std::string _gcode = GCodeWriter::set_additional_fan(m_additional_fan_speed);
        // A chunk may begin inside a template and end after it. In that case,
        // prepending would place this automatic command back inside the block.
        if (starts_in_custom_fan_control || execution_cooling)
            new_gcode += _gcode;
        else
            new_gcode = _gcode + new_gcode;
        need_set_cds_fan = false;
    }

#undef EXTRUDER_CONFIG
    return m_custom_fan_output.process(finalize_cooling_buffer(std::move(new_gcode)), m_config.gcode_flavor);
}
#undef MAX_ADDITIONAL_LAYES
} // namespace Slic3r
