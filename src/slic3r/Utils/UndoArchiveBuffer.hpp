#ifndef slic3r_UndoArchiveBuffer_hpp_
#define slic3r_UndoArchiveBuffer_hpp_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <istream>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <streambuf>

namespace Slic3r {
namespace UndoRedo {
namespace ArchiveBuffer {

// The buffer borrows immutable history bytes. No writable get area is exposed,
// so putback cannot modify the underlying snapshot.
class InputBuffer final : public std::streambuf {
public:
    InputBuffer(const char* data, size_t size) : m_data(data), m_size(size)
    {
        if (data == nullptr && size != 0u)
            throw std::invalid_argument("Undo input buffer has no data");
    }

    InputBuffer(const InputBuffer&) = delete;
    InputBuffer& operator=(const InputBuffer&) = delete;
    InputBuffer(InputBuffer&&) = delete;
    InputBuffer& operator=(InputBuffer&&) = delete;

    size_t size() const { return m_size; }
    size_t remaining() const { return m_size - m_read; }
    size_t read_size() const { return m_read; }

protected:
    int_type underflow() override
    {
        return remaining() == 0u ? traits_type::eof()
            : traits_type::to_int_type(m_data[m_read]);
    }

    int_type uflow() override
    {
        const int_type value = underflow();
        if (!traits_type::eq_int_type(value, traits_type::eof()))
            ++m_read;
        return value;
    }

    std::streamsize xsgetn(char* output, std::streamsize requested) override
    {
        if (requested <= 0)
            return 0;
        const size_t count = size_t((std::min)(uintmax_t(requested), uintmax_t(remaining())));
        if (count != 0u) {
            std::memcpy(output, m_data + m_read, count);
            m_read += count;
        }
        return std::streamsize(count);
    }

    std::streamsize showmanyc() override
    {
        return std::streamsize((std::min)(uintmax_t(remaining()),
            uintmax_t((std::numeric_limits<std::streamsize>::max)())));
    }

private:
    const char* m_data;
    size_t m_size;
    size_t m_read = 0u;
};

// The destination is allocated once by the caller. A short write reports an
// exhausted bound to cereal without reallocating or touching adjacent bytes.
class OutputBuffer final : public std::streambuf {
public:
    OutputBuffer(char* data, size_t size) : m_data(data), m_size(size)
    {
        if (data == nullptr && size != 0u)
            throw std::invalid_argument("Undo output buffer has no data");
    }

    OutputBuffer(const OutputBuffer&) = delete;
    OutputBuffer& operator=(const OutputBuffer&) = delete;
    OutputBuffer(OutputBuffer&&) = delete;
    OutputBuffer& operator=(OutputBuffer&&) = delete;

    size_t size() const { return m_size; }
    size_t remaining() const { return m_size - m_written; }
    size_t written() const { return m_written; }

protected:
    int_type overflow(int_type value = traits_type::eof()) override
    {
        if (traits_type::eq_int_type(value, traits_type::eof()))
            return traits_type::not_eof(value);
        if (remaining() == 0u)
            return traits_type::eof();
        m_data[m_written++] = traits_type::to_char_type(value);
        return value;
    }

    std::streamsize xsputn(const char* input, std::streamsize requested) override
    {
        if (requested <= 0)
            return 0;
        const size_t count = size_t((std::min)(uintmax_t(requested), uintmax_t(remaining())));
        if (count != 0u) {
            std::memcpy(m_data + m_written, input, count);
            m_written += count;
        }
        return std::streamsize(count);
    }

private:
    char* m_data;
    size_t m_size;
    size_t m_written = 0u;
};

class InputStream final : public std::istream {
public:
    InputStream(const char* data, size_t size) : std::istream(nullptr), m_buffer(data, size)
    {
        this->rdbuf(&m_buffer);
    }

    InputStream(const InputStream&) = delete;
    InputStream& operator=(const InputStream&) = delete;
    InputStream(InputStream&&) = delete;
    InputStream& operator=(InputStream&&) = delete;

    size_t size() const { return m_buffer.size(); }
    size_t remaining() const { return m_buffer.remaining(); }
    size_t read_size() const { return m_buffer.read_size(); }

private:
    InputBuffer m_buffer;
};

class OutputStream final : public std::ostream {
public:
    OutputStream(char* data, size_t size) : std::ostream(nullptr), m_buffer(data, size)
    {
        this->rdbuf(&m_buffer);
    }

    OutputStream(const OutputStream&) = delete;
    OutputStream& operator=(const OutputStream&) = delete;
    OutputStream(OutputStream&&) = delete;
    OutputStream& operator=(OutputStream&&) = delete;

    size_t size() const { return m_buffer.size(); }
    size_t remaining() const { return m_buffer.remaining(); }
    size_t written() const { return m_buffer.written(); }

private:
    OutputBuffer m_buffer;
};

} // namespace ArchiveBuffer
} // namespace UndoRedo
} // namespace Slic3r

#endif // slic3r_UndoArchiveBuffer_hpp_
