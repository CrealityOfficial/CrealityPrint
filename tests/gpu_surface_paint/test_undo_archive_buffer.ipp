#include "slic3r/Utils/UndoArchiveBuffer.hpp"
#include "slic3r/Utils/UndoPaintArchive.hpp"
#include "libslic3r/ObjectID.hpp"

#include <cereal/archives/binary.hpp>
#include <cereal/types/base_class.hpp>
// ObjectWithTimestamp is polymorphic; base_class requires the caster definition.
#include <cereal/types/polymorphic.hpp>

#include <array>
#include <cstring>
#include <vector>

namespace undo_archive_buffer_test {

namespace Buffer = Slic3r::UndoRedo::ArchiveBuffer;
namespace Paint = Slic3r::UndoRedo::PaintArchive;

static void check(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

struct TimestampedValue : Slic3r::ObjectWithTimestamp {
    TimestampedValue() : ObjectWithTimestamp(-1) {}
};

static void run()
{
    Buffer::InputStream empty_input(nullptr, 0u);
    Buffer::OutputStream empty_output(nullptr, 0u);
    check(empty_input.good() && empty_output.good() &&
        empty_input.remaining() == 0u && empty_input.read_size() == 0u &&
        empty_output.remaining() == 0u && empty_output.written() == 0u,
        "empty external buffers started in an invalid state");
    check(empty_input.rdbuf()->sgetc() == std::char_traits<char>::eof() &&
        empty_input.rdbuf()->sgetn(nullptr, 0) == 0 &&
        empty_output.rdbuf()->sputn(nullptr, 0) == 0 &&
        empty_output.rdbuf()->sputc('x') == std::char_traits<char>::eof(),
        "zero-length external buffers crossed their bounds");
    bool invalid_input = false, invalid_output = false;
    try {
        Buffer::InputBuffer invalid(nullptr, 1u);
    } catch (const std::invalid_argument&) {
        invalid_input = true;
    }
    try {
        Buffer::OutputBuffer invalid(nullptr, 1u);
    } catch (const std::invalid_argument&) {
        invalid_output = true;
    }
    check(invalid_input && invalid_output, "nonempty null external buffer was admitted");

    const std::array<char, 5> source{{'A', '\0', char(0xffu), '\0', 'Z'}};
    Buffer::InputStream input(source.data(), source.size());
    check(input.peek() == 'A' && input.read_size() == 0u && input.remaining() == 5u,
        "input peek consumed a byte");
    check(input.get() == 'A' && input.read_size() == 1u && input.remaining() == 4u,
        "input get failed to advance its bound");
    input.putback('B');
    check(input.fail() && input.read_size() == 1u && source[0u] == 'A',
        "read-only external buffer allowed snapshot modification through putback");
    input.clear();
    std::array<char, 6> result{{'?', '?', '?', '?', '?', '?'}};
    input.read(result.data(), std::streamsize(result.size()));
    check(input.fail() && input.eof() && input.gcount() == 4 &&
        input.read_size() == source.size() && input.remaining() == 0u &&
        std::memcmp(result.data(), source.data() + 1u, 4u) == 0 && result[4u] == '?',
        "bounded binary input lost zero bytes or read beyond its source");
    check(input.rdbuf()->sgetn(result.data(), 1) == 0,
        "exhausted external input read another byte");

    std::array<char, 7> destination{{'<', '?', '?', '?', '?', '?', '>'}};
    Buffer::OutputStream output(destination.data() + 1u, 5u);
    output.put(source[0u]);
    check(output.good() && output.written() == 1u && output.remaining() == 4u,
        "single-byte external output failed to advance its bound");
    output.write(source.data() + 1u, 4);
    output.flush();
    check(output.good() && output.written() == 5u && output.remaining() == 0u &&
        std::memcmp(destination.data() + 1u, source.data(), source.size()) == 0 &&
        destination.front() == '<' && destination.back() == '>',
        "fixed output changed binary data, grew, or touched adjacent bytes");
    output.put('X');
    check(output.fail() && output.written() == 5u && destination.back() == '>',
        "exhausted external output accepted another byte");
    std::array<char, 5> short_destination{{'<', '?', '?', '?', '>'}};
    Buffer::OutputBuffer short_output(short_destination.data() + 1u, 3u);
    check(short_output.sputn(source.data(), std::streamsize(source.size())) == 3 &&
        short_output.written() == 3u && short_output.remaining() == 0u &&
        std::memcmp(short_destination.data() + 1u, source.data(), 3u) == 0 &&
        short_destination.front() == '<' && short_destination.back() == '>',
        "over-limit output did not report a bounded short write");

    Slic3r::TriangleSelector::TriangleSplittingData paint;
    paint.triangles_to_split.emplace_back(7, 0);
    paint.bitstream = {true, false, false, true, false, true, false, false, true};
    paint.used_states.assign(37u, false);
    paint.used_states[22u] = true;
    TimestampedValue timestamp_source;
    timestamp_source.touch();
    timestamp_source.touch();
    const auto usage = Paint::byte_usage(paint);
    const size_t total_bytes = sizeof(uint64_t) + size_t(usage.archive_bytes);
    std::vector<char> history(total_bytes + 2u, '?');
    history.front() = '<';
    history.back() = '>';
    Buffer::OutputStream history_output(history.data() + 1u, total_bytes);
    {
        cereal::BinaryOutputArchive archive(history_output);
        archive(cereal::base_class<Slic3r::ObjectWithTimestamp>(&timestamp_source));
        Paint::save(archive, paint);
    }
    check(history_output.written() == total_bytes && history_output.remaining() == 0u &&
        history.front() == '<' && history.back() == '>',
        "timestamp base and compact paint exceeded their preallocated history interval");
    TimestampedValue timestamp_restored;
    Slic3r::TriangleSelector::TriangleSplittingData paint_restored;
    Buffer::InputStream history_input(history.data() + 1u, total_bytes);
    {
        cereal::BinaryInputArchive archive(history_input);
        archive(cereal::base_class<Slic3r::ObjectWithTimestamp>(&timestamp_restored));
        check(history_input.read_size() == sizeof(uint64_t) &&
            history_input.remaining() == usage.archive_bytes,
            "timestamp base consumed unexpected history bytes");
        Paint::load(archive, paint_restored, history_input.remaining());
    }
    check(timestamp_restored.timestamp() == timestamp_source.timestamp() &&
        paint_restored == paint && history_input.remaining() == 0u &&
        history_input.read_size() == total_bytes,
        "direct external history stream lost timestamp or compact paint data");

    bool write_rejected = false, read_rejected = false;
    try {
        cereal::BinaryOutputArchive archive(history_output);
        const uint8_t value = 1u;
        archive(value);
    } catch (const cereal::Exception&) {
        write_rejected = true;
    }
    try {
        cereal::BinaryInputArchive archive(history_input);
        uint8_t value = 0u;
        archive(value);
    } catch (const cereal::Exception&) {
        read_rejected = true;
    }
    check(write_rejected && read_rejected &&
        history_output.written() == total_bytes && history_input.read_size() == total_bytes &&
        history.front() == '<' && history.back() == '>',
        "cereal did not reject reads or writes beyond the fixed history interval");

    Buffer::OutputStream undersized(history.data() + 1u, total_bytes - 1u);
    bool compact_write_rejected = false;
    try {
        cereal::BinaryOutputArchive archive(undersized);
        archive(cereal::base_class<Slic3r::ObjectWithTimestamp>(&timestamp_source));
        Paint::save(archive, paint);
    } catch (const cereal::Exception&) {
        compact_write_rejected = true;
    }
    check(compact_write_rejected && undersized.written() == total_bytes - 1u &&
        history.front() == '<' && history.back() == '>',
        "compact history output silently expanded an undersized interval");
}

} // namespace undo_archive_buffer_test
