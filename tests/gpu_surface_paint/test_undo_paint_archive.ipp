#include "slic3r/Utils/UndoPaintArchive.hpp"

#include <cereal/archives/binary.hpp>
#include <cereal/types/vector.hpp>

#include <cstring>
#include <sstream>
#include <stdexcept>
#include <string>

namespace undo_paint_archive_test {

using Data = Slic3r::TriangleSelector::TriangleSplittingData;
namespace Archive = Slic3r::UndoRedo::PaintArchive;

static void check(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

struct Writer {
    std::string bytes;
    size_t largest_write = 0u;

    void saveBinary(const void* source, std::streamsize size)
    {
        check(size >= 0, "negative archive write");
        largest_write = (std::max)(largest_write, size_t(size));
        bytes.append(static_cast<const char*>(source), size_t(size));
    }
};

struct Reader {
    const std::string& bytes;
    size_t offset = 0u;
    size_t largest_read = 0u;

    void loadBinary(void* output, std::streamsize size)
    {
        if (size < 0 || size_t(size) > bytes.size() - offset)
            throw cereal::Exception("test archive is truncated");
        largest_read = (std::max)(largest_read, size_t(size));
        std::memcpy(output, bytes.data() + offset, size_t(size));
        offset += size_t(size);
    }
};

static Data fixture(size_t bit_count, size_t mapping_count = 3u)
{
    Data data;
    for (size_t item = 0u; item < mapping_count; ++item)
        data.triangles_to_split.emplace_back(int(item * 17u), int(item * 11u));
    data.bitstream.resize(bit_count);
    for (size_t bit = 0u; bit < bit_count; ++bit)
        data.bitstream[bit] = bit % 17u == 0u || bit % 19u < 7u;
    data.used_states.assign(37u, false);
    data.used_states[0u] = true;
    data.used_states[22u] = true;
    data.used_states[36u] = true;
    return data;
}

static void expect_failure(const std::string& bytes, uint64_t available_bytes)
{
    Data current = fixture(31u);
    const Data original = current;
    Reader reader{bytes};
    bool rejected = false;
    try {
        Archive::load(reader, current, available_bytes);
    } catch (const cereal::Exception&) {
        rejected = true;
    }
    check(rejected && current == original,
        "invalid Undo archive was admitted or changed the current annotation");
}

static void set_u64(std::string& bytes, size_t offset, uint64_t value)
{
    for (unsigned byte = 0u; byte < 8u; ++byte)
        bytes[offset + byte] = char(uint8_t(value >> (byte * 8u)));
}

static void run()
{
    static_assert(Archive::kScratchBytes <= 64u * 1024u, "Undo scratch exceeds its bound");
    const std::array<size_t, 12> bit_lengths{{0u, 1u, 7u, 8u, 9u, 31u,
        64u, 65u, Archive::kScratchBytes * 8u - 1u,
        Archive::kScratchBytes * 8u, Archive::kScratchBytes * 8u + 1u,
        Archive::kScratchBytes * 16u + 19u}};
    for (const size_t bit_count : bit_lengths) {
        Data input = fixture(bit_count, bit_count == bit_lengths.back()
            ? Archive::kScratchBytes / 8u + 5u : 3u);
        input.triangles_to_split[0u].triangle_idx = (std::numeric_limits<int>::min)();
        input.triangles_to_split[1u].triangle_idx = -1;
        input.triangles_to_split[1u].bitstream_start_idx = (std::numeric_limits<int>::max)();
        input.triangles_to_split[2u] = input.triangles_to_split[0u];
        Writer writer;
        const auto saved = Archive::save(writer, input);
        Data output = fixture(23u);
        Reader reader{writer.bytes};
        const auto loaded = Archive::load(reader, output, writer.bytes.size());
        check(output == input, "Undo packed archive changed mapping order, values, or bits");
        check(saved.archive_bytes == writer.bytes.size() &&
            loaded.archive_bytes == reader.offset &&
            loaded.payload_bytes == saved.payload_bytes &&
            saved.scratch_bytes == Archive::kScratchBytes,
            "Undo packed archive byte accounting differs from physical I/O");
        check(writer.largest_write <= Archive::kScratchBytes &&
            reader.largest_read <= Archive::kScratchBytes,
            "Undo packed archive issued an unbounded I/O block");
    }

    Data empty;
    empty.used_states.clear();
    Writer empty_writer;
    check(Archive::save(empty_writer, empty).archive_bytes == Archive::kHeaderBytes,
        "empty Undo archive contains an unexpected payload");
    Reader empty_reader{empty_writer.bytes};
    Data empty_output = fixture(8u);
    Archive::load(empty_reader, empty_output, empty_writer.bytes.size());
    check(empty_output == empty, "empty Undo archive retained prior annotation data");

    Data exact;
    exact.triangles_to_split.emplace_back(0x12345678, -2);
    exact.bitstream = {true, false, true, false, false, false, false, true, true};
    exact.used_states = {false, true, false, false, false, false, false, false, true, true};
    Writer exact_writer;
    Archive::save(exact_writer, exact);
    const auto& bytes = exact_writer.bytes;
    const size_t bits_offset = Archive::kHeaderBytes + 8u;
    check(bytes.compare(0u, 8u, "URPAINT1") == 0 &&
        uint8_t(bytes[Archive::kHeaderBytes]) == 0x78u &&
        uint8_t(bytes[Archive::kHeaderBytes + 3u]) == 0x12u &&
        uint8_t(bytes[Archive::kHeaderBytes + 4u]) == 0xfeu &&
        uint8_t(bytes[Archive::kHeaderBytes + 7u]) == 0xffu &&
        uint8_t(bytes[bits_offset]) == 0x85u &&
        uint8_t(bytes[bits_offset + 1u]) == 0x01u &&
        uint8_t(bytes[bits_offset + 2u]) == 0x02u &&
        uint8_t(bytes[bits_offset + 3u]) == 0x03u,
        "Undo archive violated little-endian mapping or low-bit-first packing");

    // Exercise real cereal archives as well as the instrumented bounded I/O.
    std::ostringstream compact_stream(std::ios::out | std::ios::binary);
    {
        cereal::BinaryOutputArchive archive(compact_stream);
        Archive::save(archive, exact);
    }
    check(compact_stream.str() == bytes, "cereal adapter changed the compact wire format");
    std::istringstream compact_input(compact_stream.str(), std::ios::in | std::ios::binary);
    Data real_output;
    {
        cereal::BinaryInputArchive archive(compact_input);
        Archive::load(archive, real_output, bytes.size());
    }
    check(real_output == exact, "cereal compact archive lost annotation data");
    std::ostringstream legacy_stream(std::ios::out | std::ios::binary);
    {
        cereal::BinaryOutputArchive archive(legacy_stream);
        archive(exact);
    }
    check(legacy_stream.str().size() == 8u + exact.bitstream.size() +
        exact.used_states.size() + 3u * sizeof(cereal::size_type),
        "Undo packing changed the default annotation cereal representation");

    for (size_t length = 0u; length < bytes.size(); ++length) {
        const std::string truncated = bytes.substr(0u, length);
        expect_failure(truncated, truncated.size());
        expect_failure(truncated, bytes.size());
    }
    const std::array<size_t, 3> unsupported_header_offsets{{0u, 8u, 12u}};
    for (const size_t offset : unsupported_header_offsets) {
        std::string invalid = bytes;
        invalid[offset] ^= 1;
        expect_failure(invalid, invalid.size());
    }
    std::string invalid = bytes;
    invalid.push_back('\0');
    expect_failure(invalid, invalid.size());
    invalid = bytes;
    set_u64(invalid, 40u, 0u);
    expect_failure(invalid, invalid.size());
    for (const size_t offset : std::array<size_t, 3>{{16u, 24u, 32u}}) {
        invalid = bytes;
        set_u64(invalid, offset, (std::numeric_limits<uint64_t>::max)());
        expect_failure(invalid, invalid.size());
    }
    invalid = bytes;
    invalid[bits_offset + 1u] = char(uint8_t(invalid[bits_offset + 1u]) | 0x80u);
    expect_failure(invalid, invalid.size());
    invalid = bytes;
    invalid.back() = char(uint8_t(invalid.back()) | 0x80u);
    expect_failure(invalid, invalid.size());

    bool overflow_rejected = false;
    try {
        Archive::byte_usage((std::numeric_limits<uint64_t>::max)(), 0u, 0u);
    } catch (const cereal::Exception&) {
        overflow_rejected = true;
    }
    check(overflow_rejected, "Undo archive mapping byte multiplication overflowed");
    const auto measured = Archive::byte_usage(4157036u, 1154214480u, 0u);
    check(measured.payload_bytes == 177533098u &&
        measured.expanded_payload_bytes == 1187470768u &&
        measured.archive_bytes == measured.payload_bytes + Archive::kHeaderBytes,
        "measured giant annotation compact accounting is incorrect");
}

} // namespace undo_paint_archive_test
