#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_MSC_VER) && _MSC_VER < 1930
extern "C" const void* __stdcall __std_find_trivial_1(
    const void* const first, const void* const last, const std::uint8_t value) noexcept
{
    const auto* const begin = static_cast<const unsigned char*>(first);
    const auto* const end   = static_cast<const unsigned char*>(last);
    if (begin >= end)
        return last;

    const void* const result = std::memchr(begin, value, static_cast<std::size_t>(end - begin));
    return result ? result : last;
}

extern "C" const void* __stdcall __std_find_end_1(
    const void* const first1, const void* const last1,
    const void* const first2, const std::size_t count2) noexcept
{
    const auto* const begin = static_cast<const unsigned char*>(first1);
    const auto* const end   = static_cast<const unsigned char*>(last1);
    const auto* const match = static_cast<const unsigned char*>(first2);
    const std::size_t count1 = begin < end ? static_cast<std::size_t>(end - begin) : 0;

    // std::find_end returns the end iterator for an empty pattern or when no
    // occurrence exists. Search backwards so the first match found is the
    // final occurrence required by the ABI.
    if (count2 == 0 || count2 > count1)
        return last1;

    std::size_t offset = count1 - count2;
    do {
        if (std::memcmp(begin + offset, match, count2) == 0)
            return begin + offset;
    } while (offset-- != 0);

    return last1;
}
#endif
