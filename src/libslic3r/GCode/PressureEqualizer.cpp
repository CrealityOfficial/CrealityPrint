#include <iostream>
#include <memory.h>
#include <cstring>
#include <cfloat>
#include <algorithm>
#include <string_view>
#include <utility>
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include "../libslic3r.h"
#include "../PrintConfig.hpp"
#include "../LocalesUtils.hpp"
#include "../GCode.hpp"

#include "PressureEqualizer.hpp"
#include "fast_float/fast_float.h"
#include "GCodeWriter.hpp"

namespace Slic3r {

static const std::string EXTRUSION_ROLE_TAG = ";_EXTRUSION_ROLE:";
static const std::string EXTRUDE_END_TAG = ";_EXTRUDE_END";
static const std::string EXTRUDE_SET_SPEED_TAG = ";_EXTRUDE_SET_SPEED";
static const std::string EXTERNAL_PERIMETER_TAG = ";_EXTERNAL_PERIMETER";
static const std::string INTERNAL_PERIMETER_TAG = ";_INTERNAL_PERIMETER";


// Maximum segment length to split a long segment if the initial and the final flow rate differ.
// Smaller value means a smoother transition between two different flow rates.
static constexpr float max_segment_length = 5.f;


// For how many GCode lines back will adjust a flow rate from the latest line.
// Bigger values affect the GCode export speed a lot, and smaller values could
// affect how distant will be propagated a flow rate adjustment.
static constexpr int max_look_back_limit = 128;

// Max non-extruding XY distance (travel move) in mm between two continous extrusions where we pretend
// its all one continous extruded line. Above this distance we assume extruder pressure hits 0
// This exists because often there's tiny travel moves between stuff like infill 
// lines where some extruder pressure will remain (so we should equalize between these small travels)
static constexpr long max_ignored_gap_between_extruding_segments = 3;

PressureEqualizer::PressureEqualizer(const Slic3r::GCodeConfig &config) : m_use_relative_e_distances(config.use_relative_e_distances.value)
{
    // Preallocate some data, so that output_buffer.data() will return an empty string.
    output_buffer.assign(32, 0);
    output_buffer_length      = 0;
    output_buffer_prev_length = 0;

    m_extrusion_rate_smoothing_external_perimeter_only = config.extrusion_rate_smoothing_external_perimeter_only.value;
    m_current_extruder = 0;
    // Zero the position of the XYZE axes + the current feed
    memset(m_current_pos, 0, sizeof(float) * 5);
    m_current_extrusion_role = ExtrusionRole::erNone;
    // Expect the first command to fill the nozzle (deretract).
    m_retracted = true;
    
    m_max_segment_length = 2.f;

    // Calculate filamet crossections for the multiple extruders.
    m_filament_crossections.clear();
    for (double r : config.filament_diameter.values) {
        double a = 0.25f * M_PI * r * r;
        m_filament_crossections.push_back(float(a));
    }

    // Volumetric rate of a 0.45mm x 0.2mm extrusion at 60mm/s XY movement: 0.45*0.2*60*60=5.4*60 = 324 mm^3/min
    // Volumetric rate of a 0.45mm x 0.2mm extrusion at 20mm/s XY movement: 0.45*0.2*20*60=1.8*60 = 108 mm^3/min
    // Slope of the volumetric rate, changing from 20mm/s to 60mm/s over 2 seconds: (5.4-1.8)*60*60/2=60*60*1.8 = 6480 mm^3/min^2 = 1.8 mm^3/s^2
    
    if(config.max_volumetric_extrusion_rate_slope.value > 0){
		m_max_volumetric_extrusion_rate_slope_positive = float(config.max_volumetric_extrusion_rate_slope.value) * 60.f * 60.f;
    	m_max_volumetric_extrusion_rate_slope_negative = float(config.max_volumetric_extrusion_rate_slope.value) * 60.f * 60.f;
    	m_max_segment_length = float(config.max_volumetric_extrusion_rate_slope_segment_length.value);
    }

    for (ExtrusionRateSlope &extrusion_rate_slope : m_max_volumetric_extrusion_rate_slopes) {
        extrusion_rate_slope.negative = m_max_volumetric_extrusion_rate_slope_negative;
        extrusion_rate_slope.positive = m_max_volumetric_extrusion_rate_slope_positive;
    }
    
	// Don't regulate the pressure before and after ironing.
    for (const ExtrusionRole er : {ExtrusionRole::erIroning}) {
        m_max_volumetric_extrusion_rate_slopes[size_t(er)].negative = 0;
        m_max_volumetric_extrusion_rate_slopes[size_t(er)].positive = 0;
    }

    opened_extrude_set_speed_block = false;

#ifdef PRESSURE_EQUALIZER_STATISTIC
    m_stat.reset();
#endif

#ifdef PRESSURE_EQUALIZER_DEBUG
    line_idx = 0;
#endif
}

void PressureEqualizer::process_layer(const std::string &gcode)
{
    if (!gcode.empty()) {
        const char *gcode_begin = gcode.c_str();
        while (*gcode_begin != 0) {
            // Find end of the line.
            const char *gcode_end = gcode_begin;
            // Slic3r always generates end of lines in a Unix style.
            for (; *gcode_end != 0 && *gcode_end != '\n'; ++gcode_end);

            m_gcode_lines.emplace_back();
            if (!this->process_line(gcode_begin, gcode_end, m_gcode_lines.back())) {
                // The line has to be forgotten. It contains comment marks, which shall be filtered out of the target g-code.
                m_gcode_lines.pop_back();
            }
            gcode_begin = gcode_end;
            if (*gcode_begin == '\n')
                ++gcode_begin;
        }
    }
    
    // at this point, we have an entire layer of gcode lines loaded into m_gcode_lines
    // now we will split the mix of travels and extrudes into segments of continous extrusion and process those
    // We skip over large travels, and pretend small ones are part of a continous extrusion segment
    // Solver-only geometry: lazy, shared by overlapping windows, destroyed
    // before output_gcode_line() can split or mutate any coordinates.
    std::vector<float> solve_lengths;
    const auto solve_segment = [&](long begin, long end) {
        // Windows overlap within a segment: keep their original inclusive order.
        for (int i = begin; i <= end; ++i) {
            const auto start_idx = std::max<long>(begin, i - max_look_back_limit);
            adjust_volumetric_rate(start_idx, i, solve_lengths);
        }
    };
    // Only descriptors are staged, never copies of GCodeLine or text. Segment
    // discovery reads coordinates/type/ZAA flags, none modified by the solver.
    const bool collect_segments = m_gcode_lines.size() >= 512;
    std::vector<std::pair<long, long>> segments;
    size_t substantial_segments = 0;
    bool disjoint_segments = true;
    size_t window_work = 0;
    constexpr size_t parallel_min_window_work = 32768;
    long idx_end_current_extrusion = 0;
    while (idx_end_current_extrusion < m_gcode_lines.size()) {
        // find beginning of next extrusion segment from current pos
        const long idx_begin_current_extrusion   = find_if(m_gcode_lines.begin() + idx_end_current_extrusion, m_gcode_lines.end(),
                                                          [](const GCodeLine &line) { return line.extruding() && !line.zaa_protected; }) - m_gcode_lines.begin();
        // No eligible extrusion remains; do not form a window at end().
        if (idx_begin_current_extrusion == m_gcode_lines.size())
            break;
        // (extrusion begin idx = extrusion end idx) here because we start with extrusion length of zero
        idx_end_current_extrusion = idx_begin_current_extrusion;

        // inner loop extends the extrusion segment over small travel moves
        while (idx_end_current_extrusion < m_gcode_lines.size()) {
            // find end of the current extrusion segment
            const auto just_after_end_extrusion = find_if(m_gcode_lines.begin() + idx_end_current_extrusion, m_gcode_lines.end(),
                                                          [](const GCodeLine &line) { return !line.extruding() || line.zaa_protected || line.zaa_boundary; });
            idx_end_current_extrusion = std::max<long>(0,(just_after_end_extrusion - m_gcode_lines.begin()) - 1);
            const long idx_begin_segment_continuation = advance_segment_beyond_small_gap(idx_end_current_extrusion);
            if (idx_begin_segment_continuation > idx_end_current_extrusion) {
                // extend the continous line over the small gap
                idx_end_current_extrusion = idx_begin_segment_continuation;
                continue; // keep going, loop again to find new end of extrusion segment
            } else {
                // gap to next extrude is too big, stop looking forward. We've found end of this segment
                break;
            }
        }

        // Record this independent interval, or solve it immediately on the small-input path.
        // Each solver walks its overlapping windows in the original forward order.
        // The end index is inclusive: the final extrusion must also drive a window.
        if (collect_segments) {
            disjoint_segments = disjoint_segments &&
                idx_begin_current_extrusion <= idx_end_current_extrusion &&
                (segments.empty() || segments.back().second < idx_begin_current_extrusion);
            segments.emplace_back(idx_begin_current_extrusion, idx_end_current_extrusion);
            const size_t length = size_t(idx_end_current_extrusion - idx_begin_current_extrusion + 1);
            substantial_segments += length >= 3;
            // Saturated scheduling estimate; never changes a business predicate.
            const size_t bounded_length = std::min(length, parallel_min_window_work);
            const size_t work = bounded_length * std::min(bounded_length, size_t(max_look_back_limit));
            window_work += std::min(work, parallel_min_window_work - window_work);
        } else {
            solve_segment(idx_begin_current_extrusion, idx_end_current_extrusion);
        }
        // current extrusion is all done processing so advance beyond it for next loop
        idx_end_current_extrusion++;
    }
    if (collect_segments) {
        if (disjoint_segments && substantial_segments >= 2 && window_work >= parallel_min_window_work) {
            // Allocate before dispatch: lazy vector initialization inside workers
            // would race. Each segment then owns a disjoint cache/line interval.
            solve_lengths.assign(m_gcode_lines.size(), -1.f);
            tbb::parallel_for(tbb::blocked_range<size_t>(0, segments.size()),
                [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t i = range.begin(); i != range.end(); ++i)
                        solve_segment(segments[i].first, segments[i].second);
                });
        } else {
            for (const auto& segment : segments)
                solve_segment(segment.first, segment.second);
        }
    }
}

long PressureEqualizer::advance_segment_beyond_small_gap(const long idx_orig)
{
    // this should only be run on the last extruding line before a gap
    assert(m_gcode_lines[idx_orig].extruding());
    double distance_traveled = 0.0;
    // start at beginning of gap, advance till extrusion found or gap too big
    for (auto idx_cur_pos = idx_orig + 1; idx_cur_pos < m_gcode_lines.size(); idx_cur_pos++) {
        if (m_gcode_lines[idx_cur_pos].zaa_protected || m_gcode_lines[idx_cur_pos].zaa_boundary)
            return idx_orig;
        // started extruding again! return segment extension
        if (m_gcode_lines[idx_cur_pos].extruding()) {
            return idx_cur_pos;
        }

        distance_traveled += m_gcode_lines[idx_cur_pos].dist_xy();
        // gap too big, dont extend segment
        if (distance_traveled > max_ignored_gap_between_extruding_segments) {
            return idx_orig;
        }
    }
    // looped until end of layer and couldn't extend extrusion
     return idx_orig;
}

LayerResult PressureEqualizer::process_layer(LayerResult &&input)
{
    const bool   is_first_layer       = m_layer_results.empty();
    const size_t next_layer_first_idx = m_gcode_lines.size();

    if (!input.nop_layer_result) {
        this->process_layer(input.gcode);
        if (input.cooling_buffer_flush)
            m_zaa_interval.finish_layer();
        input.gcode.clear(); // GCode is already processed, so it isn't needed to store it.
        m_layer_results.emplace(new LayerResult(input));
    }

    if (is_first_layer) // Buffer previous input result and output NOP.
        return LayerResult::make_nop_layer_result();

    // Export previous layer.
    LayerResult *prev_layer_result = m_layer_results.front();
    m_layer_results.pop();

    output_buffer_length      = 0;
    output_buffer_prev_length = 0;
    for (size_t line_idx = 0; line_idx < next_layer_first_idx; ++line_idx)
        output_gcode_line(line_idx);
    m_gcode_lines.erase(m_gcode_lines.begin(), m_gcode_lines.begin() + int(next_layer_first_idx));

    if (output_buffer_length > 0)
        prev_layer_result->gcode = std::string(output_buffer.data());

    assert(!input.nop_layer_result || m_layer_results.empty());
    LayerResult out = std::move(*prev_layer_result);
    delete prev_layer_result;
    return out;
}

// Is a white space?
static inline bool is_ws(const char c) { return c == ' ' || c == '\t'; }
// Is it an end of line? Consider a comment to be an end of line as well.
static inline bool is_eol(const char c) { return c == 0 || c == '\r' || c == '\n' || c == ';'; }
// Is it a white space or end of line?
static inline bool is_ws_or_eol(const char c) { return is_ws(c) || is_eol(c); }

// Eat whitespaces.
static void eatws(const char *&line)
{
    while (is_ws(*line)) 
        ++ line;
}

// Parse an int starting at the current position of a line.
// If succeeded, the line pointer is advanced.
static inline int parse_int(const char *&line)
{
    char *endptr = nullptr;
    long result = strtol(line, &endptr, 10);
    if (endptr == nullptr || !is_ws_or_eol(*endptr))
        throw Slic3r::InvalidArgument("PressureEqualizer: Error parsing an int");
    line = endptr;
    return int(result);
}

float string_to_float_decimal_point(const char *line, const size_t str_len, size_t* pos)
{
    float out;
    size_t p = fast_float::from_chars(line, line + str_len, out).ptr - line;
    if (pos)
        *pos = p;
    return out;
}

// Parse an int starting at the current position of a line.
// If succeeded, the line pointer is advanced.
static inline float parse_float(const char *&line, const size_t line_length)
{
    size_t endptr = 0;
    auto   result = string_to_float_decimal_point(line, line_length, &endptr);
    if (endptr == 0 || !is_ws_or_eol(*(line + endptr)))
        throw Slic3r::RuntimeError("PressureEqualizer: Error parsing a float");
    line = line + endptr;
    return result;
}

static double parse_exact_e(const char *&line, const size_t line_length)
{
    double value = 0.;
    const auto parsed = fast_float::from_chars(line, line + line_length, value);
    if (parsed.ec != std::errc() || parsed.ptr == line || !is_ws_or_eol(*parsed.ptr) || !std::isfinite(value))
        throw Slic3r::RuntimeError("PressureEqualizer: Error parsing an extrusion value");
    line = parsed.ptr;
    return value;
}

bool PressureEqualizer::process_line(const char *line, const char *line_end, GCodeLine &buf)
{
    const size_t len = line_end - line;
    const std::string_view str_line(line, len);
    const ZaaIntervalMarker zaa_marker = m_zaa_interval.consume_line(str_line);
    const bool              zaa_inside = m_zaa_interval.inside();
    if (strncmp(line, EXTRUSION_ROLE_TAG.data(), EXTRUSION_ROLE_TAG.length()) == 0) {
        line += EXTRUSION_ROLE_TAG.length();
        int role = atoi(line);
        m_current_extrusion_role = ExtrusionRole(role);
        m_current_perimeter_index.reset();
#ifdef PRESSURE_EQUALIZER_DEBUG
        ++line_idx;
#endif
        return false;
    }

    // Set the type, copy the line to the buffer.
    buf.type = GCODELINETYPE_OTHER;
    buf.modified = false;
    buf.exact_e_start = m_current_exact_e;
    buf.exact_e_delta = 0.;
    buf.relative_e = m_use_relative_e_distances;
    if (buf.raw.size() < len + 1)
        buf.raw.assign(line, line + len + 1);
    else
        memcpy(buf.raw.data(), line, len);
    buf.raw[len] = 0;
    buf.raw_length = len;
    buf.zaa_boundary  = zaa_marker != ZaaIntervalMarker::None;
    buf.zaa_protected = zaa_inside && zaa_marker == ZaaIntervalMarker::None;

    memcpy(buf.pos_start, m_current_pos, sizeof(float)*5);
    memcpy(buf.pos_end, m_current_pos, sizeof(float)*5);
    memset(buf.pos_provided, 0, 5);
    buf.pos_start_xyz_known = m_current_xyz_known;

    buf.volumetric_extrusion_rate = 0.f;
    buf.volumetric_extrusion_rate_start = 0.f;
    buf.volumetric_extrusion_rate_end = 0.f;
    buf.max_volumetric_extrusion_rate_slope_positive = 0.f;
    buf.max_volumetric_extrusion_rate_slope_negative = 0.f;
	buf.extrusion_role = m_current_extrusion_role;
    buf.perimeter_index = m_current_perimeter_index;

    const bool found_extrude_set_speed_tag = str_line.find(EXTRUDE_SET_SPEED_TAG) != std::string_view::npos;
    const bool found_extrude_end_tag = str_line.find(EXTRUDE_END_TAG) != std::string_view::npos;
    assert(!found_extrude_set_speed_tag || !found_extrude_end_tag);

    if (found_extrude_set_speed_tag)
        this->opened_extrude_set_speed_block = true;
    else if (found_extrude_end_tag)
        this->opened_extrude_set_speed_block = false;

    // Parse the G-code line, store the result into the buf.
    switch (toupper(*line ++)) {
    case 'G': {
        int gcode = -1;
        try {
            gcode = parse_int(line);
        } catch (Slic3r::InvalidArgument &) {
            // Ignore invalid GCodes.
            eatws(line);
            break;
        }

        assert(gcode != -1);
        eatws(line);
        switch (gcode) {
        case 0:
        case 1:
        {
            // G0, G1: A FFF 3D printer does not make a difference between the two.
            const bool external_feature = m_current_extrusion_role == ExtrusionRole::erExternalPerimeter ||
                                          m_current_extrusion_role == ExtrusionRole::erOverhangPerimeter;
            buf.adjustable_flow = this->opened_extrude_set_speed_block && !buf.zaa_protected &&
                                  (!m_extrusion_rate_smoothing_external_perimeter_only || external_feature);
            buf.extrude_set_speed_tag = found_extrude_set_speed_tag;
            buf.extrude_end_tag = found_extrude_end_tag;
            float new_pos[5];
            memcpy(new_pos, m_current_pos, sizeof(float)*5);
            bool  changed[5] = { false, false, false, false, false };
            while (!is_eol(*line)) {
                const char axis = toupper(*line++);
                int  i = -1;
                switch (axis) {
                case 'X':
                case 'Y':
                case 'Z':
                    i = axis - 'X';
                    break;
                case 'E':
                    i = 3;
                    break;
                case 'F':
                    i = 4;
                    break;
                default:
                    break;
                }
                if (i != -1) {
                    buf.pos_provided[i] = true;
                    if (i < 3)
                        m_current_xyz_known[i] = true;
                    if (i == 3) {
                        const double value = parse_exact_e(line, line_end - line);
                        buf.exact_e_delta = m_use_relative_e_distances ? value : value - m_current_exact_e;
                        m_current_exact_e = m_use_relative_e_distances ? m_current_exact_e + value : value;
                        // Preserve the existing float pressure/rate calculation.
                        new_pos[i] = float(value);
                        if (m_use_relative_e_distances) new_pos[i] += m_current_pos[i];
                    } else {
                        new_pos[i] = parse_float(line, line_end - line);
                    }
                    changed[i] = new_pos[i] != m_current_pos[i];
                    eatws(line);
                }
            }

            if (m_current_extrusion_role == ExtrusionRole::erExternalPerimeter) {
                m_current_perimeter_index = 0;
            } else if (m_current_extrusion_role == ExtrusionRole::erPerimeter) {
                const size_t internal_perimeter_pos = str_line.rfind(INTERNAL_PERIMETER_TAG);
                if (internal_perimeter_pos != std::string_view::npos) {
                    uint16_t    perimetr_index = 0;
                    const char* start_ptr      = str_line.data() + internal_perimeter_pos + INTERNAL_PERIMETER_TAG.size();
                    const char* end_ptr        = str_line.data() + str_line.size();
                    const auto  res            = std::from_chars(start_ptr, end_ptr, perimetr_index);
                    if (res.ec == std::errc()) {
                        m_current_perimeter_index = perimetr_index;
                    }
                }
            } else {
                m_current_perimeter_index.reset();
            }

            buf.perimeter_index = m_current_perimeter_index;

            if (changed[3]) {
                // Extrusion, retract or unretract.
                float diff = new_pos[3] - m_current_pos[3];
                if (diff < 0) {
                    buf.type = GCODELINETYPE_RETRACT;
                    m_retracted = true;
                } else if (! changed[0] && ! changed[1] && ! changed[2]) {
                    // assert(m_retracted);
                    buf.type = GCODELINETYPE_UNRETRACT;
                    m_retracted = false;
                } else {
                    assert(changed[0] || changed[1]);
                    // Moving in XY plane.
                    buf.type = GCODELINETYPE_EXTRUDE;
                    // Calculate the volumetric extrusion rate.
                    float diff[4];
                    for (size_t i = 0; i < 4; ++ i)
                        diff[i] = new_pos[i] - m_current_pos[i];
                    // volumetric extrusion rate = A_filament * F_xyz * L_e / L_xyz [mm^3/min]
                    float len2 = diff[0]*diff[0]+diff[1]*diff[1]+diff[2]*diff[2];
                    float rate = m_filament_crossections[m_current_extruder] * new_pos[4] * sqrt((diff[3]*diff[3])/len2);
                    buf.volumetric_extrusion_rate       = rate;
                    buf.volumetric_extrusion_rate_start = rate;
                    buf.volumetric_extrusion_rate_end   = rate;

#ifdef PRESSURE_EQUALIZER_STATISTIC
                    m_stat.update(rate, sqrt(len2));
#endif
#ifdef PRESSURE_EQUALIZER_DEBUG
                    if (rate < 40.f) {
                        printf("Extremely low flow rate: %f. Line %d, Length: %f, extrusion: %f Old position: (%f, %f, %f), new position: (%f, %f, %f)\n",
                               rate, int(line_idx), sqrt(len2), sqrt((diff[3] * diff[3]) / len2), m_current_pos[0], m_current_pos[1], m_current_pos[2],
                               new_pos[0], new_pos[1], new_pos[2]);
                    }
#endif
                }
            } else if (changed[0] || changed[1] || changed[2]) {
                // Moving without extrusion.
                buf.type = GCODELINETYPE_MOVE;
            }
            memcpy(m_current_pos, new_pos, sizeof(float) * 5);
            break;
        }
        case 92: 
        {
            // G92 : Set Position
            // Set a logical coordinate position to a new value without actually moving the machine motors.
            // Which axes to set?
            while (!is_eol(*line)) {
                const char axis = toupper(*line++);
                switch (axis) {
                case 'X':
                case 'Y':
                case 'Z':
                    m_current_pos[axis - 'X'] = (!is_ws_or_eol(*line)) ? parse_float(line, line_end - line) : 0.f;
                    m_current_xyz_known[axis - 'X'] = true;
                    break;
                case 'E':
                    m_current_exact_e = (!is_ws_or_eol(*line)) ? parse_exact_e(line, line_end - line) : 0.;
                    m_current_pos[3] = float(m_current_exact_e);
                    break;
                default:
                    break;
                }
                eatws(line);
            }
            break;
        }
        case 10:
        case 22:
            // Firmware retract.
            buf.type = GCODELINETYPE_RETRACT;
            m_retracted = true;
            break;
        case 11:
        case 23:
            // Firmware unretract.
            buf.type = GCODELINETYPE_UNRETRACT;
            m_retracted = false;
            break;
        default:
            // Unknown commands (including homing) may change the coordinate system.
            m_current_xyz_known.fill(false);
            // Ignore the rest.
        break;
        }
        break;
    }
    case 'M': {
        // Templates may switch modes while buffered layers are still pending.
        // Each G1 carries its own mode; output must not use a later line's mode.
        try {
            const int code = parse_int(line);
            if (code == 82) m_use_relative_e_distances = false;
            if (code == 83) m_use_relative_e_distances = true;
        } catch (const Slic3r::InvalidArgument &) {
            // Preserve the existing treatment of unrecognized M commands.
        }
        eatws(line);
        // Be conservative around firmware-specific macros and coordinate offsets.
        m_current_xyz_known.fill(false);
        // Ignore the rest of the M-codes.
        break;
    }
    case 'T':
    {
        m_current_xyz_known.fill(false);
        // Activate an extruder head.
        int new_extruder = -1;
        try {
            new_extruder = parse_int(line);
        } catch (Slic3r::InvalidArgument &) {
            // Ignore invalid GCodes starting with T.
            eatws(line);
            break;
        }
        assert(new_extruder != -1);

        if (new_extruder != int(m_current_extruder)) {
            m_current_extruder = new_extruder;
            m_retracted = true;
            buf.type = GCODELINETYPE_TOOL_CHANGE;
        } else {
            buf.type = GCODELINETYPE_NOOP;
        }
        break;
    }
    }

    buf.extruder_id = m_current_extruder;
    memcpy(buf.pos_end, m_current_pos, sizeof(float)*5);
#ifdef PRESSURE_EQUALIZER_DEBUG
    ++line_idx;
#endif
    return true;
}

void PressureEqualizer::output_gcode_line(const size_t line_idx)
{
    GCodeLine &line = m_gcode_lines[line_idx];
    if (!line.modified) {
        push_to_output(line.raw.data(), line.raw_length, true);
        return;
    }

    // The line was modified.
    // Find the comment.
    const char *comment = line.raw.data();
    while (*comment != ';' && *comment != 0) ++comment;
    if (*comment != ';')
        comment = nullptr;

    // Keep candidate sampling unchanged. Only coalesce consecutive equal-speed
    // outputs from this original G1, retaining each speed-change endpoint.
    int64_t emitted_e_units = line.relative_e ? 0 :
        std::llround(line.exact_e_start * GCodeFormatter::pow_10[GCodeFormatter::E_EXPORT_DIGITS]);
    std::optional<OutputSegment> pending;
    const auto flush_segment = [&]() {
        if (pending) {
            push_line_to_output(line_idx, *pending);
            pending.reset();
        }
    };
    const auto emit_segment = [&](float feedrate, const char *segment_comment, double fraction) {
        // Use exactly the speed that the formatter will write for comparison.
        if (feedrate < 60.f)
            feedrate = 60.f;
        feedrate = std::round(feedrate / 60.0) * 60.0;

        OutputSegment segment;
        std::copy_n(line.pos_start, 4, segment.pos_start.begin());
        std::copy_n(line.pos_end, 4, segment.pos_end.begin());
        segment.start_xyz_known = line.pos_start_xyz_known;
        segment.feedrate = feedrate;
        // Difference cumulative integer units, never independently round pieces.
        const double value = line.relative_e ? line.exact_e_delta * fraction :
            line.exact_e_start + line.exact_e_delta * fraction;
        const int64_t units = std::llround(value * GCodeFormatter::pow_10[GCodeFormatter::E_EXPORT_DIGITS]);
        segment.relative_e_units = units - emitted_e_units;
        segment.absolute_e_end_units = units;
        emitted_e_units = units;
        segment.comment = segment_comment;
        segment.mergeable = line.dist_xyz2() > 0.f && line.exact_e_delta > 0.;

        if (pending && pending->mergeable && segment.mergeable &&
            pending->feedrate == segment.feedrate && segment_comment == nullptr &&
            std::equal(pending->pos_end.begin(), pending->pos_end.end(), line.pos_start)) {
            pending->pos_end = segment.pos_end;
            pending->relative_e_units += segment.relative_e_units;
            pending->absolute_e_end_units = segment.absolute_e_end_units;
        } else {
            flush_segment();
            pending = segment;
        }
        // The planning cursor advances for every candidate, even when output
        // is deferred. The pending segment retains its own starting XYZ state.
        for (size_t axis = 0; axis < 3; ++axis)
            if (line.pos_provided[axis])
                line.pos_start_xyz_known[axis] = true;
    };

    // get the gcode line length
    float l = line.dist_xyz();
    // number of segments this line can be broken down to
    auto nSegments = size_t(ceil(l / m_max_segment_length));

    // Orca:
    // Calculate the absolute difference in volumetric extrusion rate between the start and end point of the line.
    // Quantize it to 1mm3/min (0.016mm3/sec).
    int delta_volumetric_rate = std::round(std::max({
        fabs(line.volumetric_extrusion_rate_end - line.volumetric_extrusion_rate_start),
        // For line with accel-then-decel, we also calc the max difference to the peak
        fabs(line.volumetric_extrusion_rate - line.volumetric_extrusion_rate_start),
        fabs(line.volumetric_extrusion_rate - line.volumetric_extrusion_rate_end),
    }));

    // Emit the line with lowered extrusion rates.
    // Orca:
    // First, check if the change in volumetric extrusion rate is trivial (less than 10mm3/min -> 0.16mm3/sec (5mm/sec speed for a 0.25 mm nozzle).
    // Or if the line size is equal in length with the smallest segment.
    // If so, then emit the line as a single extrusion, i.e. dont split into segments.
    constexpr int NON_TRIVIAL_RATE_DELTA = 10;
    if (nSegments == 1 || delta_volumetric_rate < NON_TRIVIAL_RATE_DELTA) {
        emit_segment(line.feedrate() * line.volumetric_correction_avg(), comment, 1.);
    } else // The line needs to be split the line into segments and apply extrusion rate smoothing
    {
        const float original_feedrate = line.feedrate();
        // Update the initial and final feed rate values.
        line.pos_start[4] = line.volumetric_extrusion_rate_start * line.pos_end[4] / line.volumetric_extrusion_rate;
        line.pos_end  [4] = line.volumetric_extrusion_rate_end   * line.pos_end[4] / line.volumetric_extrusion_rate;

        // Handle special case where both start & end extrusion rates are smaller than the original extrusion rate,
        // which means we need to do an accel-then-decel movements to achieve potentially max print speed
        if (line.volumetric_extrusion_rate > line.volumetric_extrusion_rate_start &&
            line.volumetric_extrusion_rate > line.volumetric_extrusion_rate_end) {
            // total extrusion amount of the original line
            const double original_extrusion = (double) l * line.volumetric_extrusion_rate / original_feedrate;

            // make sure there is a steady segment that's no shorter than `m_max_segment_length`
            const double min_steady_extrusion = original_extrusion * m_max_segment_length / l;
            const double max_sloped_extrusion = original_extrusion - min_steady_extrusion;
            assert(max_sloped_extrusion > 0);

            // Calculate the maximum possible peak extrusion rate
            // amount of extrusion if accelerate from volumetric_extrusion_rate_start to volumetric_extrusion_rate then
            // decelerate from volumetric_extrusion_rate to volumetric_extrusion_rate_end with max slope rate
            const auto   pow2              = [](const double x) { return x * x; };
            const double e_2               = pow2(line.volumetric_extrusion_rate);
            const double e0_2              = pow2(line.volumetric_extrusion_rate_start);
            const double e1_2              = pow2(line.volumetric_extrusion_rate_end);
            const double sp                = line.max_volumetric_extrusion_rate_slope_positive;
            const double sn                = line.max_volumetric_extrusion_rate_slope_negative;
            const double sloped_extrusion  = (e_2 - e0_2) / 2 / sp + (e_2 - e1_2) / 2 / sn;

            double target_max_extrusion_rate = line.volumetric_extrusion_rate;
            if (sloped_extrusion > max_sloped_extrusion) {
                // We don't have enough time to accel to max possible extrusion rate
                // now we calculate the actual possible value
                target_max_extrusion_rate = std::sqrt((2 * max_sloped_extrusion * sp * sn + sn * e0_2 + sp * e1_2) / (sp + sn));

                // Worst case: we don't have enough time to do an accl-steady-decel movement at all, fallback to the old fashion
                // single slope mode
                if (target_max_extrusion_rate <= line.volumetric_extrusion_rate_start ||
                    target_max_extrusion_rate <= line.volumetric_extrusion_rate_end) {
                    goto single_slope_fallback;  // TODO: FIXIT: better way than a goto?
                }
            }
            assert(target_max_extrusion_rate > line.volumetric_extrusion_rate_start);
            assert(target_max_extrusion_rate > line.volumetric_extrusion_rate_end);
            assert(target_max_extrusion_rate <= line.volumetric_extrusion_rate);

            // if the extrusion rate change is trivial, then ignore this algorithm and use the single sloped version instead
            delta_volumetric_rate = std::round(std::min({ // important! it's MIN here not max!
                fabs(target_max_extrusion_rate - line.volumetric_extrusion_rate_start),
                fabs(target_max_extrusion_rate - line.volumetric_extrusion_rate_end),
            }));

            if (delta_volumetric_rate >= NON_TRIVIAL_RATE_DELTA) {
                // we then have the target max feedrate when we reach target_max_extrusion_rate
                const double target_max_feedrate = original_feedrate * target_max_extrusion_rate / line.volumetric_extrusion_rate;
                assert(target_max_feedrate <= original_feedrate);

                // calculate the accel and deccel time & length
                const double t_acc = (target_max_extrusion_rate - line.volumetric_extrusion_rate_start) / sp;
                const double l_acc = t_acc * (target_max_feedrate + line.pos_start[4]) / 2;
                const double t_dec = (target_max_extrusion_rate - line.volumetric_extrusion_rate_end) / sn;
                const double l_dec = t_dec * (target_max_feedrate + line.pos_end[4]) / 2;

                float pos_end_bak[5];
                memcpy(pos_end_bak, line.pos_end, sizeof(float) * 5); // backup the final pos
                float pos_start[5];
                float pos_end[5];
                memcpy(pos_start, line.pos_start, sizeof(float) * 5);
                memcpy(pos_end, line.pos_end, sizeof(float) * 5);

                // calculate the end pos of the accel slope
                const double fraction_acc_end = l_acc / l;
                const double fraction_dec_start = (l - l_dec) / l;
                float t = float(fraction_acc_end);
                for (int i = 0; i < 4; ++i) {
                    pos_end[i]           = pos_start[i] + (pos_end_bak[i] - pos_start[i]) * t;
                }
                // emit accel slope in nSegments
                nSegments = size_t(ceil(l_acc / m_max_segment_length));
                assert(nSegments > 0);
                for (size_t i = 1; i <= nSegments; ++i) {
                    t = float(i) / float(nSegments);
                    for (size_t j = 0; j < 4; ++j) {
                        line.pos_end[j]      = pos_start[j] + (pos_end[j] - pos_start[j]) * t;
                    }
                    // Interpolate the feed rate at the center of the segment.
                    emit_segment(pos_start[4] + (target_max_feedrate - pos_start[4]) * (float(i) - 0.5f) / float(nSegments), comment,
                                 fraction_acc_end * double(i) / double(nSegments));
                    comment = nullptr;
                    memcpy(line.pos_start, line.pos_end, sizeof(float)*5);
                }

                // calculate the end pos of the steady segment
                t = float(fraction_dec_start);
                for (int i = 0; i < 4; ++i) {
                    line.pos_end[i] = pos_start[i] + (pos_end_bak[i] - pos_start[i]) * t;
                }
                // emit the steady feed rate segment
                emit_segment(target_max_feedrate, nullptr, fraction_dec_start);
                memcpy(line.pos_start, line.pos_end, sizeof(float) * 5);

                // calculate the start pos of the decl slope
                memcpy(pos_start, line.pos_end, sizeof(float) * 5);
                line.pos_start[4] = target_max_feedrate;
                pos_start[4]      = target_max_feedrate;
                // emit deccel slope in nSegments
                nSegments = size_t(ceil(l_dec / m_max_segment_length));
                assert(nSegments > 0);
                for (size_t i = 1; i <= nSegments; ++ i) {
                    t = float(i) / float(nSegments);
                    for (size_t j = 0; j < 4; ++ j) {
                        line.pos_end[j] = i == nSegments ? pos_end_bak[j] :
                            pos_start[j] + (pos_end_bak[j] - pos_start[j]) * t;
                    }
                    // Interpolate the feed rate at the center of the segment.
                    emit_segment(pos_start[4] + (pos_end_bak[4] - pos_start[4]) * (float(i) - 0.5f) / float(nSegments), nullptr,
                                 i == nSegments ? 1. : fraction_dec_start +
                                     (1. - fraction_dec_start) * double(i) / double(nSegments));
                    memcpy(line.pos_start, line.pos_end, sizeof(float)*5);
                }

                flush_segment();
                return;
            }
        }
single_slope_fallback:
        bool accelerating = line.volumetric_extrusion_rate_start < line.volumetric_extrusion_rate_end;
        float feed_avg = 0.5f * (line.pos_start[4] + line.pos_end[4]);
        // Limiting volumetric extrusion rate slope for this segment.
        float max_volumetric_extrusion_rate_slope = accelerating ? line.max_volumetric_extrusion_rate_slope_positive :
                                                                   line.max_volumetric_extrusion_rate_slope_negative;
        // Total time for the segment, corrected for the possibly lowered volumetric feed rate,
        // if accelerating / decelerating over the complete segment.
        float t_total = line.dist_xyz() / feed_avg;
        // Time of the acceleration / deceleration part of the segment, if accelerating / decelerating
        // with the maximum volumetric extrusion rate slope.
        float t_acc    = std::fabs(line.volumetric_extrusion_rate_start - line.volumetric_extrusion_rate_end) / max_volumetric_extrusion_rate_slope;
        float l_acc    = l;
        float l_steady = 0.f;
        if (t_acc < t_total) {
            // One may achieve higher print speeds if part of the segment is not speed limited.
            l_acc    = t_acc * feed_avg;
            l_steady = l - l_acc;
            if (l_steady < 0.5f * m_max_segment_length) {
                l_acc    = l;
                l_steady = 0.f;
            } else
                nSegments = size_t(ceil(l_acc / m_max_segment_length));
        }
        float pos_start[5];
        float pos_end[5];
        float pos_end2[4];
        memcpy(pos_start, line.pos_start, sizeof(float) * 5);
        memcpy(pos_end, line.pos_end, sizeof(float) * 5);
        double fraction_start = 0., fraction_end = 1.;
        if (l_steady > 0.f) {
            // There will be a steady feed segment emitted.
            if (accelerating) {
                // Prepare the final steady feed rate segment.
                memcpy(pos_end2, pos_end, sizeof(float)*4);
                float t = l_acc / l;
                fraction_end = double(t);
                for (int i = 0; i < 4; ++ i) {
                    pos_end[i] = pos_start[i] + (pos_end[i] - pos_start[i]) * t;
                }
            } else {
                // Emit the steady feed rate segment.
                float t = l_steady / l;
                fraction_start = double(t);
                for (int i = 0; i < 4; ++ i) {
                    line.pos_end[i] = pos_start[i] + (pos_end[i] - pos_start[i]) * t;
                }
                emit_segment(pos_start[4], comment, fraction_start);
                comment = nullptr;

                float new_pos_start_feedrate = pos_start[4];

                memcpy(line.pos_start, line.pos_end, sizeof(float)*5);
                memcpy(pos_start, line.pos_end, sizeof(float)*5);

                line.pos_start[4] = new_pos_start_feedrate;
                pos_start[4] = new_pos_start_feedrate;
            }
        }
        // Split the segment into pieces.
        for (size_t i = 1; i < nSegments; ++ i) {
            float t = float(i) / float(nSegments);
            for (size_t j = 0; j < 4; ++ j) {
                line.pos_end[j] = pos_start[j] + (pos_end[j] - pos_start[j]) * t;
            }
            // Interpolate the feed rate at the center of the segment.
            emit_segment(pos_start[4] + (pos_end[4] - pos_start[4]) * (float(i) - 0.5f) / float(nSegments), comment,
                         fraction_start + (fraction_end - fraction_start) * double(i) / double(nSegments));
            comment = nullptr;
            memcpy(line.pos_start, line.pos_end, sizeof(float)*5);
        }
		if (l_steady > 0.f && accelerating) {
            for (int i = 0; i < 4; ++ i) {
                line.pos_end[i] = pos_end2[i];
            }
            emit_segment(pos_end[4], comment, 1.);
        } else {
            for (int i = 0; i < 4; ++ i) {
                line.pos_end[i] = pos_end[i];
            }
            emit_segment(pos_end[4], comment, 1.);
        }
    }
    flush_segment();
}

void PressureEqualizer::adjust_volumetric_rate(const size_t fist_line_idx, const size_t last_line_idx,
                                              std::vector<float>& solve_lengths)
{
    // Keep the existing minimum of three parsed records (not necessarily extrusions).
    // Two-record windows remain skipped; changing this policy needs separate evaluation.
    if (last_line_idx-fist_line_idx < 2)
        return;

    size_t       line_idx      = last_line_idx;
    if (line_idx == fist_line_idx || !m_gcode_lines[line_idx].extruding())
        // Nothing to do, the last move is not extruding.
        return;
    // Only the seeded role can become active: all other entries in the old
    // role array stayed at max(), and were skipped before any assignment.
    size_t active_role = size_t(m_gcode_lines[line_idx].extrusion_role);
    float propagated_rate = m_gcode_lines[line_idx].volumetric_extrusion_rate_start;
    auto solve_length = [&solve_lengths, this](size_t index) {
        if (solve_lengths.empty())
            solve_lengths.assign(m_gcode_lines.size(), -1.f);
        float& length = solve_lengths[index];
        if (length < 0.f)
            length = m_gcode_lines[index].dist_xyz();
        return length;
    };

    while (line_idx != fist_line_idx) {
        size_t idx_prev = line_idx - 1;
        for (; !m_gcode_lines[idx_prev].extruding() && idx_prev != fist_line_idx; --idx_prev);
        if (!m_gcode_lines[idx_prev].extruding())
            break;
        // Don't decelerate before ironing.
        if (m_gcode_lines[line_idx].extrusion_role == ExtrusionRole::erIroning) {            line_idx = idx_prev;
            continue;
        }
        // Volumetric extrusion rate at the start of the succeding segment.
        float rate_succ = m_gcode_lines[line_idx].volumetric_extrusion_rate_start;
        // What is the gradient of the extrusion rate between idx_prev and idx?
        line_idx        = idx_prev;
        GCodeLine &line = m_gcode_lines[line_idx];

        const size_t iRole = active_role;
        const float rate_slope = m_max_volumetric_extrusion_rate_slopes[iRole].negative;
        if (iRole != 0 && rate_slope != 0 && propagated_rate != std::numeric_limits<float>::max()) {

            float rate_end = propagated_rate;
            if (iRole == size_t(line.extrusion_role) && rate_succ < rate_end)
                // Limit by the succeeding volumetric flow rate.
                rate_end = rate_succ;

            // don't alter the flow rate for these extrusion types
            if (!line.adjustable_flow || line.extrusion_role == ExtrusionRole::erBridgeInfill || line.extrusion_role == ExtrusionRole::erIroning) {
                rate_end = line.volumetric_extrusion_rate_end;
            } else if (line.volumetric_extrusion_rate_end > rate_end) {
                line.volumetric_extrusion_rate_end = rate_end;
                line.max_volumetric_extrusion_rate_slope_negative = rate_slope;
                line.modified = true;
            } else if (iRole == size_t(line.extrusion_role)) {
                rate_end = line.volumetric_extrusion_rate_end;
            } else {
                // Use the original, 'floating' extrusion rate as a starting point for the limiter.
            }

            if (line.adjustable_flow) {
                float rate_start = sqrt(rate_end * rate_end + 2 * line.volumetric_extrusion_rate * solve_length(line_idx) * rate_slope / line.feedrate());
                if (rate_start < line.volumetric_extrusion_rate_start) {
                    // Limit the volumetric extrusion rate at the start of this segment due to a segment
                    // of ExtrusionType iRole, which will be extruded in the future.
                    line.volumetric_extrusion_rate_start = rate_start;
                    line.max_volumetric_extrusion_rate_slope_negative = rate_slope;
                    line.modified = true;
                }
            }
            // Don't store feed rate for ironing
            if (line.extrusion_role != ExtrusionRole::erIroning)
                propagated_rate = line.volumetric_extrusion_rate_start;
        }
    }

    active_role = size_t(m_gcode_lines[line_idx].extrusion_role);
    propagated_rate = m_gcode_lines[line_idx].volumetric_extrusion_rate_end;

    assert(m_gcode_lines[line_idx].extruding());
    while (line_idx != last_line_idx) {
        size_t idx_next = line_idx + 1;
        for (; !m_gcode_lines[idx_next].extruding() && idx_next != last_line_idx; ++idx_next);
        if (!m_gcode_lines[idx_next].extruding())
            break;
        // Don't accelerate after ironing.
        if (m_gcode_lines[line_idx].extrusion_role == ExtrusionRole::erIroning) {
            line_idx = idx_next;
            continue;
        }
        float rate_prec = m_gcode_lines[line_idx].volumetric_extrusion_rate_end;
        // What is the gradient of the extrusion rate between idx_prev and idx?
        line_idx = idx_next;
        GCodeLine &line = m_gcode_lines[line_idx];

        const size_t iRole = active_role;
        const float rate_slope = m_max_volumetric_extrusion_rate_slopes[iRole].positive;
        if (iRole != 0 && rate_slope != 0 && propagated_rate != std::numeric_limits<float>::max()) {

            float rate_start = propagated_rate;
            // don't alter the flow rate for these extrusion types
            if (!line.adjustable_flow  || line.extrusion_role == ExtrusionRole::erBridgeInfill || line.extrusion_role == ExtrusionRole::erIroning) {
                rate_start = line.volumetric_extrusion_rate_start;
            } else if (iRole == size_t(line.extrusion_role) && rate_prec < rate_start)
                rate_start = rate_prec;
            if (line.volumetric_extrusion_rate_start > rate_start) {
                line.volumetric_extrusion_rate_start = rate_start;
                line.max_volumetric_extrusion_rate_slope_positive = rate_slope;
                line.modified = true;
            } else if (iRole == size_t(line.extrusion_role)) {
                rate_start = line.volumetric_extrusion_rate_start;
            } else {
                // Use the original, 'floating' extrusion rate as a starting point for the limiter.
            }

            if (line.adjustable_flow) {
                float rate_end = sqrt(rate_start * rate_start + 2 * line.volumetric_extrusion_rate * solve_length(line_idx) * rate_slope / line.feedrate());
                if (rate_end < line.volumetric_extrusion_rate_end) {
                    // Limit the volumetric extrusion rate at the start of this segment due to a segment
                    // of ExtrusionType iRole, which was extruded before.
                    line.volumetric_extrusion_rate_end                = rate_end;
                    line.max_volumetric_extrusion_rate_slope_positive = rate_slope;
                    line.modified                                     = true;
                }
            }
            // Don't store feed rate for ironing
            if (line.extrusion_role != ExtrusionRole::erIroning)
                propagated_rate = line.volumetric_extrusion_rate_end;
        }
    }
}

inline void PressureEqualizer::push_to_output(GCodeG1Formatter &formatter)
{
    return this->push_to_output(formatter.string(), false);
}

inline void PressureEqualizer::push_to_output(const std::string &text, bool add_eol)
{
    return this->push_to_output(text.data(), text.size(), add_eol);
}

inline void PressureEqualizer::push_to_output(const char *text, const size_t len, bool add_eol)
{
    // New length of the output buffer content.
    size_t len_new = output_buffer_length + len + 1;
    if (add_eol)
        ++len_new;

    // Resize the output buffer to a power of 2 higher than the required memory.
    if (output_buffer.size() < len_new) {
        size_t v = len_new;
        // Compute the next highest power of 2 of 32-bit v
        // http://graphics.stanford.edu/~seander/bithacks.html
        v--;
        v |= v >> 1;
        v |= v >> 2;
        v |= v >> 4;
        v |= v >> 8;
        v |= v >> 16;
        v++;
        output_buffer.resize(v);
    }

    // Copy the text to the output.
    if (len != 0) {
        memcpy(output_buffer.data() + output_buffer_length, text, len);
        this->output_buffer_prev_length = this->output_buffer_length;
        output_buffer_length += len;
    }
    if (add_eol)
        output_buffer[output_buffer_length++] = '\n';
    output_buffer[output_buffer_length] = 0;
}

inline bool is_just_line_with_extrude_set_speed_tag(const std::string &line)
{
    if (line.empty() && !boost::starts_with(line, "G1 ") && !boost::ends_with(line, EXTRUDE_SET_SPEED_TAG))
        return false;

    const char       *p_line   = line.data() + 3;
    const char *const line_end = line.data() + line.length() - 1;
    while (!is_eol(*p_line)) {
        if (toupper(*p_line++) == 'F')
            break;
        else
            return false;
    }
    parse_float(p_line, line_end - p_line);
    eatws(p_line);
    p_line += EXTRUDE_SET_SPEED_TAG.length();
    return p_line <= line_end && is_eol(*p_line);
}

void PressureEqualizer::push_line_to_output(const size_t line_idx, const OutputSegment &segment)
{
    const GCodeLine &line = m_gcode_lines[line_idx];
    if (line_idx > 0 && output_buffer_length > 0) {
        const std::string prev_line_str = std::string(output_buffer.begin() + int(this->output_buffer_prev_length),
                                                      output_buffer.begin() + int(this->output_buffer_length) + 1);
        if (is_just_line_with_extrude_set_speed_tag(prev_line_str))
            this->output_buffer_length = this->output_buffer_prev_length; // Remove the last line because it only sets the speed for an empty block of g-code lines, so it is useless.
        else
            push_to_output(EXTRUDE_END_TAG.data(), EXTRUDE_END_TAG.length(), true);
    } else
        push_to_output(EXTRUDE_END_TAG.data(), EXTRUDE_END_TAG.length(), true);

    GCodeG1Formatter feedrate_formatter;
    feedrate_formatter.emit_f(segment.feedrate);
    feedrate_formatter.emit_string(std::string(EXTRUDE_SET_SPEED_TAG.data(), EXTRUDE_SET_SPEED_TAG.length()));
    if (line.extrusion_role == ExtrusionRole::erExternalPerimeter)
        feedrate_formatter.emit_string(std::string(EXTERNAL_PERIMETER_TAG.data(), EXTERNAL_PERIMETER_TAG.length()));
    else if (line.extrusion_role == ExtrusionRole::erPerimeter && line.perimeter_index.has_value()) {
        feedrate_formatter.emit_string(std::string(INTERNAL_PERIMETER_TAG.data(), INTERNAL_PERIMETER_TAG.length()) + std::to_string(*line.perimeter_index));
    }

    push_to_output(feedrate_formatter);

    // Drop only generated motion that is empty at the actual export precision.
    // Keep its F block above: the following source move may inherit that speed.
    // An unknown starting axis must still be explicitly positioned once.
    bool moves_xyz = false;
    for (size_t axis = 0; axis < 3; ++axis)
        if (line.pos_provided[axis] && (!segment.start_xyz_known[axis] ||
            GCodeFormatter::quantize_xyzf(segment.pos_start[axis]) != GCodeFormatter::quantize_xyzf(segment.pos_end[axis])))
            moves_xyz = true;
    const bool moves_e = segment.relative_e_units != 0;
    if (!moves_xyz && !moves_e) {
        if (segment.comment != nullptr)
            push_to_output(segment.comment, std::strlen(segment.comment));
        return;
    }

    GCodeG1Formatter extrusion_formatter;
    // Preserve supplied XY fields, including repeats, just like GCodeWriter.
    for (size_t axis_idx = 0; axis_idx < 2; ++axis_idx)
        if (line.pos_provided[axis_idx])
            extrusion_formatter.emit_axis(char('X' + axis_idx), segment.pos_end[axis_idx], GCodeFormatter::XYZF_EXPORT_DIGITS);
    if (line.pos_provided[2]) {
        // Compare emitted precision, not an epsilon: tiny real Z changes must survive.
        if (!segment.start_xyz_known[2] ||
            GCodeFormatter::quantize_xyzf(segment.pos_end[2]) != GCodeFormatter::quantize_xyzf(segment.pos_start[2]))
            extrusion_formatter.emit_axis('Z', segment.pos_end[2], GCodeFormatter::XYZF_EXPORT_DIGITS);
    }
    extrusion_formatter.emit_axis('E', double(line.relative_e ? segment.relative_e_units : segment.absolute_e_end_units) *
        GCodeFormatter::pow_10_inv[GCodeFormatter::E_EXPORT_DIGITS], GCodeFormatter::E_EXPORT_DIGITS);

    if (segment.comment != nullptr)
        extrusion_formatter.emit_string(std::string(segment.comment));

    push_to_output(extrusion_formatter);
}

} // namespace Slic3r
