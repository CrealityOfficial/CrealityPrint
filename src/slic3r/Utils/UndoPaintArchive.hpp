#ifndef slic3r_UndoPaintArchive_hpp_
#define slic3r_UndoPaintArchive_hpp_

#include "libslic3r/TriangleSelector.hpp"

#include <cereal/cereal.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ios>
#include <limits>
#include <utility>
#include <vector>

namespace Slic3r {
namespace UndoRedo {
namespace PaintArchive {

constexpr uint64_t kMagic = 0x31544e4941505255ull; // "URPAINT1" in little endian.
constexpr uint32_t kVersion = 1u;
constexpr size_t kHeaderBytes = 48u;
constexpr size_t kScratchBytes = 64u * 1024u;

struct Usage {
    uint64_t mapping_count = 0u;
    uint64_t bit_count = 0u;
    uint64_t used_state_count = 0u;
    uint64_t mapping_bytes = 0u;
    uint64_t bitstream_bytes = 0u;
    uint64_t used_state_bytes = 0u;
    uint64_t payload_bytes = 0u;
    uint64_t archive_bytes = 0u;
    uint64_t expanded_payload_bytes = 0u;
    uint64_t scratch_bytes = kScratchBytes;
};

namespace detail {

inline uint64_t checked_add(uint64_t left, uint64_t right)
{
    if (right > (std::numeric_limits<uint64_t>::max)() - left)
        throw cereal::Exception("Undo paint archive length overflow");
    return left + right;
}

inline uint64_t checked_mapping_bytes(uint64_t count)
{
    if (count > (std::numeric_limits<uint64_t>::max)() / 8u)
        throw cereal::Exception("Undo paint archive mapping length overflow");
    return count * 8u;
}

inline uint64_t packed_bytes(uint64_t count)
{
    return count / 8u + uint64_t(count % 8u != 0u);
}

inline void put_u32(uint8_t* output, uint32_t value)
{
    for (unsigned byte = 0u; byte < 4u; ++byte)
        output[byte] = uint8_t(value >> (byte * 8u));
}

inline void put_u64(uint8_t* output, uint64_t value)
{
    for (unsigned byte = 0u; byte < 8u; ++byte)
        output[byte] = uint8_t(value >> (byte * 8u));
}

inline uint32_t get_u32(const uint8_t* input)
{
    uint32_t value = 0u;
    for (unsigned byte = 0u; byte < 4u; ++byte)
        value |= uint32_t(input[byte]) << (byte * 8u);
    return value;
}

inline uint64_t get_u64(const uint8_t* input)
{
    uint64_t value = 0u;
    for (unsigned byte = 0u; byte < 8u; ++byte)
        value |= uint64_t(input[byte]) << (byte * 8u);
    return value;
}

inline int get_i32(const uint8_t* input)
{
    static_assert(std::numeric_limits<int>::digits == 31,
        "Undo paint archive requires a 32-bit mapping integer");
    const uint32_t value = get_u32(input);
    const int64_t signed_value = value <= uint32_t((std::numeric_limits<int>::max)())
        ? int64_t(value) : int64_t(value) - (int64_t(1) << 32u);
    return int(signed_value);
}

template<class Archive>
inline void save_bits(Archive& archive, const std::vector<bool>& bits,
    std::array<uint8_t, kScratchBytes>& scratch)
{
    auto input = bits.cbegin();
    size_t remaining = bits.size();
    while (remaining != 0u) {
        const size_t count = (std::min)(remaining, kScratchBytes * 8u);
        const size_t bytes = count / 8u + size_t(count % 8u != 0u);
        for (size_t byte = 0u; byte < bytes; ++byte) {
            uint8_t value = 0u;
            const size_t width = (std::min)(size_t(8u), count - byte * 8u);
            for (size_t bit = 0u; bit < width; ++bit, ++input)
                if (*input)
                    value |= uint8_t(1u << bit);
            scratch[byte] = value;
        }
        archive.saveBinary(scratch.data(), std::streamsize(bytes));
        remaining -= count;
    }
}

template<class Archive>
inline void load_bits(Archive& archive, std::vector<bool>& bits,
    std::array<uint8_t, kScratchBytes>& scratch)
{
    auto output = bits.begin();
    size_t remaining = bits.size();
    while (remaining != 0u) {
        const size_t count = (std::min)(remaining, kScratchBytes * 8u);
        const size_t bytes = count / 8u + size_t(count % 8u != 0u);
        archive.loadBinary(scratch.data(), std::streamsize(bytes));
        if (count % 8u != 0u && (scratch[bytes - 1u] >> (count % 8u)) != 0u)
            throw cereal::Exception("Undo paint archive has nonzero tail padding");
        for (size_t byte = 0u; byte < bytes; ++byte) {
            const uint8_t value = scratch[byte];
            const size_t width = (std::min)(size_t(8u), count - byte * 8u);
            for (size_t bit = 0u; bit < width; ++bit, ++output)
                *output = (value & uint8_t(1u << bit)) != 0u;
        }
        remaining -= count;
    }
}

} // namespace detail

inline Usage byte_usage(uint64_t mapping_count, uint64_t bit_count,
    uint64_t used_state_count)
{
    Usage usage;
    usage.mapping_count = mapping_count;
    usage.bit_count = bit_count;
    usage.used_state_count = used_state_count;
    usage.mapping_bytes = detail::checked_mapping_bytes(mapping_count);
    usage.bitstream_bytes = detail::packed_bytes(bit_count);
    usage.used_state_bytes = detail::packed_bytes(used_state_count);
    usage.payload_bytes = detail::checked_add(usage.mapping_bytes,
        detail::checked_add(usage.bitstream_bytes, usage.used_state_bytes));
    usage.archive_bytes = detail::checked_add(kHeaderBytes, usage.payload_bytes);
    usage.expanded_payload_bytes = detail::checked_add(usage.mapping_bytes,
        detail::checked_add(bit_count, used_state_count));
    return usage;
}

inline Usage byte_usage(const TriangleSelector::TriangleSplittingData& data)
{
    return byte_usage(uint64_t(data.triangles_to_split.size()),
        uint64_t(data.bitstream.size()), uint64_t(data.used_states.size()));
}

// This format belongs only to the in-process Undo stack. The normal annotation
// serializer and project files retain their existing representation.
template<class Archive>
inline Usage save(Archive& archive, const TriangleSelector::TriangleSplittingData& data)
{
    const Usage usage = byte_usage(data);
    std::array<uint8_t, kScratchBytes> scratch;
    detail::put_u64(scratch.data(), kMagic);
    detail::put_u32(scratch.data() + 8u, kVersion);
    detail::put_u32(scratch.data() + 12u, 0u);
    detail::put_u64(scratch.data() + 16u, usage.mapping_count);
    detail::put_u64(scratch.data() + 24u, usage.bit_count);
    detail::put_u64(scratch.data() + 32u, usage.used_state_count);
    detail::put_u64(scratch.data() + 40u, usage.payload_bytes);
    archive.saveBinary(scratch.data(), std::streamsize(kHeaderBytes));

    size_t offset = 0u;
    while (offset < data.triangles_to_split.size()) {
        const size_t count = (std::min)(data.triangles_to_split.size() - offset,
            kScratchBytes / 8u);
        for (size_t item = 0u; item < count; ++item) {
            const auto& mapping = data.triangles_to_split[offset + item];
            detail::put_u32(scratch.data() + item * 8u, uint32_t(mapping.triangle_idx));
            detail::put_u32(scratch.data() + item * 8u + 4u,
                uint32_t(mapping.bitstream_start_idx));
        }
        archive.saveBinary(scratch.data(), std::streamsize(count * 8u));
        offset += count;
    }
    detail::save_bits(archive, data.bitstream, scratch);
    detail::save_bits(archive, data.used_states, scratch);
    return usage;
}

// available_bytes is the exact remaining object interval after its base fields.
// Only the final move publishes the decoded value; read/allocation failures leave
// the current annotation untouched.
template<class Archive>
inline Usage load(Archive& archive, TriangleSelector::TriangleSplittingData& target,
    uint64_t available_bytes)
{
    if (available_bytes < kHeaderBytes)
        throw cereal::Exception("Undo paint archive header is truncated");
    std::array<uint8_t, kScratchBytes> scratch;
    archive.loadBinary(scratch.data(), std::streamsize(kHeaderBytes));
    if (detail::get_u64(scratch.data()) != kMagic ||
        detail::get_u32(scratch.data() + 8u) != kVersion ||
        detail::get_u32(scratch.data() + 12u) != 0u)
        throw cereal::Exception("Undo paint archive format is unsupported");
    const Usage usage = byte_usage(detail::get_u64(scratch.data() + 16u),
        detail::get_u64(scratch.data() + 24u), detail::get_u64(scratch.data() + 32u));
    if (detail::get_u64(scratch.data() + 40u) != usage.payload_bytes ||
        usage.archive_bytes != available_bytes)
        throw cereal::Exception("Undo paint archive payload length is invalid");

    TriangleSelector::TriangleSplittingData candidate;
    const uint64_t size_limit = uint64_t((std::numeric_limits<size_t>::max)());
    if (usage.mapping_count > size_limit || usage.bit_count > size_limit ||
        usage.used_state_count > size_limit ||
        usage.mapping_count > uint64_t(candidate.triangles_to_split.max_size()) ||
        usage.bit_count > uint64_t(candidate.bitstream.max_size()) ||
        usage.used_state_count > uint64_t(candidate.used_states.max_size()))
        throw cereal::Exception("Undo paint archive logical length is invalid");
    candidate.triangles_to_split.resize(size_t(usage.mapping_count));
    candidate.bitstream.resize(size_t(usage.bit_count));
    candidate.used_states.resize(size_t(usage.used_state_count));

    size_t offset = 0u;
    while (offset < candidate.triangles_to_split.size()) {
        const size_t count = (std::min)(candidate.triangles_to_split.size() - offset,
            kScratchBytes / 8u);
        archive.loadBinary(scratch.data(), std::streamsize(count * 8u));
        for (size_t item = 0u; item < count; ++item) {
            auto& mapping = candidate.triangles_to_split[offset + item];
            mapping.triangle_idx = detail::get_i32(scratch.data() + item * 8u);
            mapping.bitstream_start_idx = detail::get_i32(scratch.data() + item * 8u + 4u);
        }
        offset += count;
    }
    detail::load_bits(archive, candidate.bitstream, scratch);
    detail::load_bits(archive, candidate.used_states, scratch);
    target = std::move(candidate);
    return usage;
}

} // namespace PaintArchive
} // namespace UndoRedo
} // namespace Slic3r

#endif // slic3r_UndoPaintArchive_hpp_
