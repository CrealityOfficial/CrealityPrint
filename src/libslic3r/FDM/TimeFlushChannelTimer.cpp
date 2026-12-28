#include "TimeFlushChannelTimer.hpp"

#include <algorithm>

namespace Slic3r {

void TimeFlushChannelTimer::start(double time)
{
    m_last_purge.fill(time);
}

void TimeFlushChannelTimer::reset(unsigned channel, double time)
{
    if (channel < channel_count)
        m_last_purge[channel] = time;
}

void TimeFlushChannelTimer::reset(const Channels& channels, double time)
{
    for (unsigned channel = 0; channel < channel_count; ++channel)
        if (channels.test(channel))
            reset(channel, time);
}

double TimeFlushChannelTimer::longest_idle(double time) const
{
    return std::max(0., time - *std::min_element(m_last_purge.begin(), m_last_purge.end()));
}

TimeFlushChannelTimer::Channels TimeFlushChannelTimer::expired(double time, double interval) const
{
    Channels channels;
    if (interval <= 0.)
        return channels;

    for (unsigned channel = 0; channel < channel_count; ++channel)
        if (time - m_last_purge[channel] >= interval)
            channels.set(channel);
    return channels;
}

} // namespace Slic3r
