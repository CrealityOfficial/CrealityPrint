#ifndef SLIC3R_TIME_FLUSH_CHANNEL_TIMER_HPP
#define SLIC3R_TIME_FLUSH_CHANNEL_TIMER_HPP

#include <array>
#include <bitset>

namespace Slic3r {

class TimeFlushChannelTimer {
public:
    static constexpr unsigned channel_count = 4;
    using Channels = std::bitset<channel_count>;

    void start(double time);
    void reset(unsigned channel, double time);
    void reset(const Channels& channels, double time);
    double longest_idle(double time) const;
    Channels expired(double time, double interval) const;

private:
    // The slicer conservatively accounts for every channel that might be heated.
    std::array<double, channel_count> m_last_purge{};
};

} // namespace Slic3r

#endif
