#include "Mp4Recorder.hpp"

#include <boost/log/trivial.hpp>

namespace Slic3r {
namespace GUI {

Mp4Recorder::Mp4Recorder() = default;
Mp4Recorder::~Mp4Recorder() = default;

bool Mp4Recorder::start(uint32_t width, uint32_t height, int fps, const std::string &path)
{
    BOOST_LOG_TRIVIAL(error) << "MP4 assembly-guide export is disabled at build time"
                             << ", frame=" << width << 'x' << height
                             << ", fps=" << fps << ", path=" << path;
    return false;
}

void Mp4Recorder::push_frame(const uint8_t *, size_t)
{
}

void Mp4Recorder::stop()
{
    m_recording.store(false);
}

} // namespace GUI
} // namespace Slic3r
