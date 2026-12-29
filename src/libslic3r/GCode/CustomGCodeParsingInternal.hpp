#ifndef slic3r_GCode_CustomGCodeParsingInternal_hpp_
#define slic3r_GCode_CustomGCodeParsingInternal_hpp_

#include <cstddef>
#include <cstdlib>
#include <string>

namespace Slic3r::detail::custom_gcode {

using std::size_t;

// Shared lexical rules for legacy custom G-code handling and receiver auditing.
inline bool parse_axis_value(const std::string& line, size_t end, char axis, double& value)
{
    const char lower_axis = char(axis - 'A' + 'a');
    bool found = false;
    for (size_t i = 0; i < end; ++i) {
        if (line[i] != axis && line[i] != lower_axis)
            continue;
        const char* number_begin = line.c_str() + i + 1;
        char* number_end = nullptr;
        const double parsed = std::strtod(number_begin, &number_end);
        if (number_end != number_begin) {
            value = parsed;
            found = true;
        }
    }
    return found;
}

inline int parse_g_command(const std::string& line, size_t end)
{
    size_t scan = 0;
    while (scan < end && (line[scan] == ' ' || line[scan] == '\t'))
        ++scan;
    if (scan >= end || (line[scan] != 'G' && line[scan] != 'g'))
        return -1;

    const char* number_begin = line.c_str() + scan + 1;
    char* number_end = nullptr;
    const long parsed = std::strtol(number_begin, &number_end, 10);
    return number_end == number_begin ? -1 : int(parsed);
}

inline bool is_toolchange_line_for_extruder(const std::string& line, size_t end, unsigned int extruder_id)
{
    size_t scan = 0;
    while (scan < end && (line[scan] == ' ' || line[scan] == '\t'))
        ++scan;
    if (scan >= end || line[scan] != 'T')
        return false;

    const char* number_begin = line.c_str() + scan + 1;
    char* number_end = nullptr;
    const unsigned long parsed = std::strtoul(number_begin, &number_end, 10);
    if (number_end == number_begin || parsed != extruder_id)
        return false;

    scan = size_t(number_end - line.c_str());
    while (scan < end && (line[scan] == ' ' || line[scan] == '\t' || line[scan] == '\r'))
        ++scan;
    return scan >= end || line[scan] == ';';
}

} // namespace Slic3r::detail::custom_gcode

#endif
