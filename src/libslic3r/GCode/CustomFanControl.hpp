#ifndef slic3r_GCode_CustomFanControl_hpp_
#define slic3r_GCode_CustomFanControl_hpp_

#include "../GCodeReader.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <tbb/parallel_for.h>

namespace Slic3r {

// Tracks the commands that a filter actually emitted, not its planned fan state.
// The fallback remains executable when the later FanMover filter is disabled.
class CustomFanControlTracker
{
public:
    static bool is_restore_command(std::string_view line)
    {
        constexpr std::string_view marker = ";_CUSTOM_FAN_RESTORE";
        const size_t pos = line.find(marker);
        return pos != std::string_view::npos &&
               (pos + marker.size() == line.size() ||
                line.find_first_of(" \t\r\n", pos + marker.size()) == pos + marker.size());
    }

    static int fan_speed_percent(const GCodeReader::GCodeLine& line, GCodeFlavor flavor, bool accept_p0 = false)
    {
        if (flavor == gcfMakerWare || flavor == gcfSailfish) {
            if (line.cmd_is("M126"))
                return 100;
            return line.cmd_is("M127") ? 0 : -1;
        }
        if (flavor == gcfMach3 || flavor == gcfMachinekit) {
            float value;
            if (line.cmd_is("M106") && line.has_value('P', value))
                return scaled_speed(value);
            if (line.cmd_is("M107") ||
                (line.cmd_is("M106") && line.has_value('S', value) && value == 0.f))
                return 0;
            return -1;
        }
        if (!line.cmd_is("M106") && !line.cmd_is("M107"))
            return -1;
        // Timed flushing also accepts P0. Other callers retain their channel convention.
        if (line.has('P') && line.p() != 1.f && !(accept_p0 && line.p() == 0.f))
            return -1;
        if (line.cmd_is("M107"))
            return 0;
        if (line.cmd_is("M106")) {
            float value = 255.f;
            line.has_value('S', value);
            return scaled_speed(value);
        }
        return -1;
    }

    static int fan_speed_percent(std::string_view raw, GCodeFlavor flavor)
    {
        raw = trim(raw);
        if (raw.empty() || raw.front() != 'M' || !is_fan_command(raw, flavor))
            return -1;
        int speed = -1;
        GCodeReader reader;
        reader.parse_line(std::string(raw), [&speed, flavor](GCodeReader&, const GCodeReader::GCodeLine& line) {
            speed = fan_speed_percent(line, flavor);
        });
        return speed;
    }

    // Observe the upstream printing commands, including those in a replaced toolchange.
    void track(const GCodeReader::GCodeLine& line, GCodeFlavor flavor, bool accept_p0 = false)
    {
        if (fan_speed_percent(line, flavor, accept_p0) >= 0)
            m_last_command = command_text(line.raw());
    }

    void track(std::string_view gcode, GCodeFlavor flavor, bool accept_p0 = false)
    {
        GCodeReader reader;
        for (size_t pos = 0; pos < gcode.size();) {
            const size_t newline = gcode.find('\n', pos);
            const size_t end = newline == std::string_view::npos ? gcode.size() : newline;
            const std::string_view line = trim(gcode.substr(pos, end - pos));
            if (!line.empty() && line.front() == 'M')
                reader.parse_line(std::string(line), [this, flavor, accept_p0](GCodeReader&, const GCodeReader::GCodeLine& parsed) {
                    track(parsed, flavor, accept_p0);
                });
            pos = newline == std::string_view::npos ? gcode.size() : newline + 1;
        }
    }

    // Empty replacement restores the entry state. A replaced block supplies its exit state.
    // The inserted custom script is excluded so temporary fan commands cannot become the target.
    std::string restore_after(std::string_view replaced_gcode, GCodeFlavor flavor, bool accept_p0 = false)
    {
        track(replaced_gcode, flavor, accept_p0);
        return m_last_command.empty() ? std::string() : m_last_command + "\n";
    }

    // Retain allocations, but reset reader/line state to match a fresh parser
    // for every command. Keep a NUL-terminated input for the existing reader.
    int cached_fan_speed_percent(std::string_view raw, GCodeFlavor flavor)
    {
        raw = trim(raw);
        if (raw.empty() || raw.front() != 'M' || !is_fan_command(raw, flavor))
            return -1;
        if (!m_fan_parser)
            m_fan_parser = std::make_unique<FanParser>();
        auto& parser = *m_fan_parser;
        parser.reader.reset();
        parser.line.reset();
        parser.input.assign(raw.data(), raw.size());
        int speed = -1;
        auto callback = [&speed, flavor](GCodeReader&, const GCodeReader::GCodeLine& line) {
            speed = fan_speed_percent(line, flavor);
        };
        parser.reader.parse_line(parser.input.c_str(), parser.input.c_str() + parser.input.size(),
                                 parser.line, callback);
        return speed;
    }

    std::string process(std::string gcode, GCodeFlavor flavor)
    {
        process_in_place(gcode, flavor);
        return gcode;
    }

    // Only discovery is parallel. Consume state in line order, including across
    // calls. Indexes are private to this call and its unchanged source text.
    // start marks the beginning of an untracked output suffix.
    void process_in_place(std::string& gcode, GCodeFlavor flavor, size_t start = 0)
    {
        for (auto& events : m_events)
            events.clear();
        if (start > gcode.size())
            throw std::logic_error("Custom fan tracking offset exceeds output size");
        if (start == gcode.size())
            return;
        const std::string_view source(gcode);
        // Small chunks stay serial; cap discovery at eight partitions. These
        // conservative scheduling limits still require end-to-end measurement.
        constexpr size_t bytes_per_task = 512 * 1024;
        const size_t task_count = std::min(m_events.size(),
            std::max(size_t(1), (source.size() - start) / bytes_per_task));
        const size_t chunk_size = (source.size() - start + task_count - 1) / task_count;
        const auto discover = [&](size_t task) {
            auto& events = m_events[task];
            events.clear();
            size_t pos = start + task * chunk_size;
            const size_t limit = std::min(source.size(), pos + chunk_size);
            // The preceding partition owns a line crossing this boundary.
            if (pos > start && source[pos - 1] != '\n') {
                const size_t newline = source.find('\n', pos);
                pos = newline == std::string_view::npos ? source.size() : newline + 1;
            }
            while (pos < limit) {
                const size_t newline = source.find('\n', pos);
                const size_t end = newline == std::string_view::npos ? source.size() : newline;
                // Index only possible state changes; ordinary movements/comments
                // need neither trimming, parsing nor reconstruction.
                if (is_event_line(source.substr(pos, end - pos), flavor))
                    events.push_back({pos, end});
                pos = newline == std::string_view::npos ? source.size() : newline + 1;
            }
        };
        if (task_count == 1)
            discover(0);
        else
            tbb::parallel_for(size_t(0), task_count, discover);

        consume_events(gcode, flavor, task_count);
        // Replacements may change every later offset. Never retain an index
        // for the next call, including when its input will be empty.
        for (auto& events : m_events)
            events.clear();
    }

    void reset()
    {
        m_last_command.clear();
        m_entry_command.clear();
        m_depth = 0;
        m_awaiting_restore = false;
        for (auto& events : m_events)
            events.clear();
    }

private:
    // Only process_in_place may call this after discovery has joined. Validate
    // all spans before advancing fan state or building replacement output.
    void consume_events(std::string& gcode, GCodeFlavor flavor, size_t task_count)
    {
        const std::string_view source(gcode);
        if (task_count > m_events.size())
            throw std::logic_error("Invalid custom fan tracking partition count");
        size_t previous_end = 0;
        for (size_t task = 0; task < task_count; ++task) {
            for (const LineSpan& event : m_events[task]) {
                if (event.begin < previous_end || event.begin >= event.end || event.end > source.size())
                    throw std::logic_error("Invalid custom fan tracking event offsets");
                previous_end = event.end;
            }
        }
        // Keep source bytes unchanged until every event has been consumed.
        bool changed = false;
        size_t copied_until = 0;
        for (size_t task = 0; task < task_count; ++task) {
            for (const LineSpan& event : m_events[task]) {
                const std::string_view raw = source.substr(event.begin, event.end - event.begin);
                const std::string_view line = trim(raw);
                std::string replacement;
                if (line == ";_CUSTOM_FAN_CONTROL_BEGIN") {
                    if (m_depth++ == 0) {
                        m_entry_command = m_last_command;
                        m_awaiting_restore = false;
                    }
                } else if (line == ";_CUSTOM_FAN_CONTROL_END") {
                    if (m_depth != 0 && --m_depth == 0)
                        m_awaiting_restore = true;
                } else if (cached_fan_speed_percent(line, flavor) >= 0) {
                    if (m_depth == 0 && m_awaiting_restore && is_restore_command(line)) {
                        if (!m_entry_command.empty())
                            replacement = m_entry_command + " ;_CUSTOM_FAN_RESTORE";
                        m_awaiting_restore = false;
                    }
                    const std::string_view command = replacement.empty() ? line : std::string_view(replacement);
                    m_last_command = std::string(trim(command.substr(0, command.find(';'))));
                    if (m_depth == 0 && m_awaiting_restore)
                        // A new printing target after END supersedes the entry state.
                        m_entry_command = m_last_command;
                }
                if (!replacement.empty()) {
                    if (!changed) {
                        m_output_scratch.clear();
                        m_output_scratch.reserve(source.size());
                        changed = true;
                    }
                    m_output_scratch.append(source.data() + copied_until, event.begin - copied_until);
                    m_output_scratch += replacement;
                    if (!raw.empty() && raw.back() == '\r')
                        m_output_scratch += '\r';
                    copied_until = event.end;
                }
            }
        }
        if (changed) {
            m_output_scratch.append(source.data() + copied_until, source.size() - copied_until);
            gcode.swap(m_output_scratch);
        }
    }

    struct FanParser {
        GCodeReader reader;
        GCodeReader::GCodeLine line;
        std::string input;
    };
    // Construct only if a fan command is encountered; discovery workers never
    // access this state. Event consumption stays serial and ordered.
    std::unique_ptr<FanParser> m_fan_parser;
    struct LineSpan { size_t begin; size_t end; };
    std::array<std::vector<LineSpan>, 8> m_events;
    std::string m_output_scratch;

    static bool is_event_line(std::string_view line, GCodeFlavor flavor)
    {
        size_t first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t' || line[first] == '\r'))
            ++first;
        line.remove_prefix(first);
        if (line.empty())
            return false;
        constexpr std::string_view control_prefix = ";_CUSTOM_FAN_CONTROL_";
        return (line.front() == 'M' && is_fan_command(line, flavor)) ||
               (line.front() == ';' && line.substr(0, control_prefix.size()) == control_prefix);
    }

    static bool is_fan_command(std::string_view line, GCodeFlavor flavor)
    {
        // Use exactly the reader's token boundaries, including comments and CRLF.
        // Other M commands cannot affect fan_speed_percent, so no reader/config
        // needs to be constructed for temperature, progress or tool commands.
        if (flavor == gcfMakerWare || flavor == gcfSailfish)
            return GCodeReader::GCodeLine::cmd_is(line, "M126") ||
                   GCodeReader::GCodeLine::cmd_is(line, "M127");
        return GCodeReader::GCodeLine::cmd_is(line, "M106") ||
               GCodeReader::GCodeLine::cmd_is(line, "M107");
    }

    static std::string command_text(std::string_view line)
    {
        return std::string(trim(line.substr(0, line.find(';'))));
    }

    static int scaled_speed(float value)
    {
        return std::isfinite(value) ? static_cast<int>(std::clamp(value, 0.f, 255.f) * (100.f / 255.f)) : -1;
    }

    static std::string_view trim(std::string_view text)
    {
        const size_t first = text.find_first_not_of(" \t\r");
        if (first == std::string_view::npos)
            return {};
        const size_t last = text.find_last_not_of(" \t\r");
        return text.substr(first, last - first + 1);
    }

    std::string m_last_command;
    std::string m_entry_command;
    unsigned int m_depth = 0;
    bool m_awaiting_restore = false;
};

} // namespace Slic3r

#endif // slic3r_GCode_CustomFanControl_hpp_
