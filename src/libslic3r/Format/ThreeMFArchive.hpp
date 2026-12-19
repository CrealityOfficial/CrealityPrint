#pragma once

#include <miniz.h>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <boost/winapi/file_management.hpp>
#endif

namespace Slic3r::ThreeMFArchive {

// Treat both separators the same on every platform. ZIP directory records may
// end in a separator, but an output file must always have a final component.
inline bool safe_path(std::string_view name, bool directory = false)
{
    if (name.empty() || name.find(':') != name.npos || name.find('\0') != name.npos)
        return false;
    while (!name.empty()) {
        const auto end = name.find_first_of("/\\");
        auto part = name.substr(0, end);
        if (part.empty() || part.back() == '.' || part.back() == ' ')
            return false; // Includes "." and ".." and Windows trailing-dot aliases.
#ifdef _WIN32
        auto stem = part.substr(0, part.find('.'));
        while (!stem.empty() && stem.back() == ' ')
            stem.remove_suffix(1);
        std::string device(stem);
        for (char &c : device)
            if (c >= 'a' && c <= 'z')
                c -= 'a' - 'A';
        if (device == "CON" || device == "PRN" || device == "AUX" || device == "NUL" ||
            device == "CONIN$" || device == "CONOUT$" ||
            (device.size() == 4 && (device.compare(0, 3, "COM") == 0 || device.compare(0, 3, "LPT") == 0) &&
             device[3] >= '0' && device[3] <= '9'))
            return false;
#endif
        if (end == name.npos)
            return true;
        name.remove_prefix(end + 1);
    }
    return directory;
}

inline bool root_marker(std::string_view name)
{
    return name == "./" || name == ".\\";
}

// Only strip complete "./" components. Never collapse empty components or
// resolve "..". The result still has to pass safe_path before it can be used.
inline std::string package_name(std::string_view raw)
{
    std::string result;
    result.reserve(raw.size());
    while (!raw.empty()) {
        const auto end = raw.find_first_of("/\\");
        const auto part = raw.substr(0, end);
        if (end == raw.npos) {
            result.append(part);
            break;
        }
        if (part != ".") {
            result.append(part);
            result += '/';
        }
        raw.remove_prefix(end + 1);
    }
    return result;
}

// Keep the indexed lookup for ordinary archives. A repacked project can
// contain "./3D/..." while its relationships still refer to "3D/...".
inline int locate_part(mz_zip_archive &zip, const std::string &name)
{
    const std::string wanted = package_name(name);
    if (!safe_path(wanted))
        return -1;
    int index = mz_zip_reader_locate_file(&zip, wanted.c_str(), nullptr, 0);
    // Repacking the entire archive with a common prefix is frequent. Avoid
    // rescanning the full directory for each submodel in such a project.
    if (index < 0)
        index = mz_zip_reader_locate_file(&zip, ("./" + wanted).c_str(), nullptr, 0);
    if (index >= 0)
        return index;
    const mz_uint count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat;
        if (mz_zip_reader_file_stat(&zip, i, &stat) && !stat.m_is_directory &&
            package_name(stat.m_filename) == wanted)
            return int(i);
    }
    return -1;
}

inline unsigned read16(const char *p)
{
    const auto *bytes = reinterpret_cast<const unsigned char *>(p);
    return bytes[0] | (unsigned(bytes[1]) << 8);
}

// Parse the complete extra-data block, including fields after the Unicode path.
inline bool unicode_path(std::string_view extra, std::string_view raw, std::string &path)
{
    path.clear();
    while (!extra.empty()) {
        if (extra.size() < 4)
            return false;
        const unsigned id = read16(extra.data()), length = read16(extra.data() + 2);
        extra.remove_prefix(4);
        if (length > extra.size())
            return false;
        if (id == 0x7075) {
            if (!path.empty() || length <= 5 || extra[0] != 1)
                return false;
            const unsigned crc = read16(extra.data() + 1) | (read16(extra.data() + 3) << 16);
            if (crc != mz_crc32(0, reinterpret_cast<const unsigned char *>(raw.data()), raw.size()))
                return false;
            path.assign(extra.data() + 5, length - 5);
            // A root marker may only repeat its exact name, never alias another entry.
            if (root_marker(raw) ? path != raw : !safe_path(package_name(path), true))
                return false;
        }
        extra.remove_prefix(length);
    }
    return true;
}

inline bool central_unicode_path(mz_zip_archive &zip, const mz_zip_archive_file_stat &stat, std::string &path)
{
    // Both miniz sizes include the trailing NUL. Reject truncated or embedded-NUL names.
    const std::string_view raw(stat.m_filename);
    if (mz_zip_reader_get_filename(&zip, stat.m_file_index, nullptr, 0) != raw.size() + 1)
        return false;
    const mz_uint size = mz_zip_reader_get_extra(&zip, stat.m_file_index, nullptr, 0);
    if (size == 0)
        return false;
    std::string extra(size, '\0');
    return mz_zip_reader_get_extra(&zip, stat.m_file_index, extra.data(), size) == size &&
           unicode_path(std::string_view(extra.data(), size - 1), raw, path);
}

inline unsigned read32(const char *p)
{
    return read16(p) | (read16(p + 2) << 16);
}

// miniz treats directories as already extracted. Check a compressed root
// marker ourselves, with bounded input and at most one byte of output.
inline bool empty_root(mz_zip_archive &zip, const mz_zip_archive_file_stat &stat,
                       const char *header, std::string_view extra, mz_uint64 data_offset)
{
    if (!stat.m_is_directory || stat.m_is_encrypted || stat.m_uncomp_size || stat.m_crc32 ||
        read16(header + 6) != stat.m_bit_flag || read16(header + 8) != stat.m_method ||
        read32(header + 14) != 0)
        return false;

    mz_uint64 packed = read32(header + 18), unpacked = read32(header + 22);
    if (packed == 0xffffffffu || unpacked == 0xffffffffu) {
        // Local ZIP64 extended information always contains both 64-bit sizes.
        bool found = false;
        while (extra.size() >= 4) {
            const auto id = read16(extra.data()), length = read16(extra.data() + 2);
            extra.remove_prefix(4);
            if (length > extra.size())
                return false;
            if (id == 1) {
                if (found || length < 16 || packed != 0xffffffffu || unpacked != 0xffffffffu)
                    return false;
                found = true;
                unpacked = read32(extra.data()) | (mz_uint64(read32(extra.data() + 4)) << 32);
                packed = read32(extra.data() + 8) | (mz_uint64(read32(extra.data() + 12)) << 32);
            }
            extra.remove_prefix(length);
        }
        if (!found)
            return false;
    }
    // A streaming writer can leave the local size zero until its data descriptor.
    const bool deferred = (stat.m_bit_flag & 8) && packed == 0;
    if (unpacked || (!deferred && packed != stat.m_comp_size))
        return false;
    if (stat.m_method == 0)
        return stat.m_comp_size == 0;

    mz_uint8 compressed[64], output[1];
    if (stat.m_method != MZ_DEFLATED || !stat.m_comp_size || stat.m_comp_size > sizeof(compressed) ||
        data_offset > zip.m_archive_size || stat.m_comp_size > zip.m_archive_size - data_offset)
        return false;
    size_t in = size_t(stat.m_comp_size), out = sizeof(output);
    if (mz_zip_read_archive_data(&zip, data_offset, compressed, in) != in)
        return false;
    tinfl_decompressor decoder;
    tinfl_init(&decoder);
    return tinfl_decompress(&decoder, compressed, &in, output, output, &out,
                            TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF | TINFL_FLAG_HAS_MORE_INPUT) == TINFL_STATUS_DONE &&
           in == stat.m_comp_size && out == 0;
}

inline bool check_local_header(mz_zip_archive &zip, const mz_zip_archive_file_stat &stat, const std::string &central)
{
    // ZIP local file header: 30 fixed bytes, then the raw name and extra fields.
    char header[30];
    const auto offset = stat.m_local_header_ofs;
    if (offset > zip.m_archive_size || zip.m_archive_size - offset < sizeof(header) ||
        mz_zip_read_archive_data(&zip, offset, header, sizeof(header)) != sizeof(header) ||
        std::string_view(header, 4) != "PK\x03\x04")
        return false;
    const unsigned name_size = read16(header + 26), extra_size = read16(header + 28);
    const std::string_view raw(stat.m_filename);
    if (name_size != raw.size() || name_size + extra_size > zip.m_archive_size - offset - sizeof(header))
        return false;
    std::string data(name_size + extra_size, '\0'), local;
    return mz_zip_read_archive_data(&zip, offset + sizeof(header), data.data(), data.size()) == data.size() &&
           std::string_view(data.data(), name_size) == raw &&
           unicode_path(std::string_view(data).substr(name_size), raw, local) &&
           (local.empty() || central.empty() || local == central) &&
           (!root_marker(raw) || empty_root(zip, stat, header, std::string_view(data).substr(name_size),
                                           offset + sizeof(header) + data.size()));
}

// Validate the entire archive before extracting anything. Retain the exact
// decoded names by index so extraction never decodes a second, unchecked path.
inline bool validated_paths(mz_zip_archive &zip, std::vector<std::string> &paths,
                            std::string (*decode_native)(const char *))
{
    paths.clear();
    // Reject collisions introduced by removing dot components, independent
    // of entry order. Preserve the existing policy for unmodified names.
    std::unordered_map<std::string, bool> raw_names, decoded_names;
    auto unique_part = [](auto &names, std::string key, bool changed) {
        for (char &c : key)
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
        auto [it, inserted] = names.emplace(std::move(key), changed);
        return inserted || (!changed && !it->second);
    };
    const mz_uint count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat;
        std::string unicode;
        if (!mz_zip_reader_file_stat(&zip, i, &stat) ||
            !central_unicode_path(zip, stat, unicode) || !check_local_header(zip, stat, unicode))
            return false;
        const std::string_view raw(stat.m_filename);
        if (root_marker(raw)) {
            // Keep the ZIP index aligned without giving this marker an extractable path.
            paths.emplace_back();
            continue;
        }
        std::string normalized = package_name(raw);
        if (!safe_path(normalized, stat.m_is_directory))
            return false;
        std::string path;
        if (stat.m_is_utf8)
            path = normalized;
        else if (!unicode.empty())
            path = std::move(unicode);
        else
            path = decode_native(stat.m_filename);
        const auto original_size = path.size();
        if (!stat.m_is_utf8)
            path = package_name(path);
        const bool changed = normalized.size() != raw.size() || path.size() != original_size;
        if (!safe_path(path, stat.m_is_directory) ||
            (!stat.m_is_directory && (!unique_part(raw_names, std::move(normalized), changed) ||
                                      !unique_part(decoded_names, path, changed))))
            return false;
        paths.emplace_back(std::move(path));
    }
    return true;
}

namespace fs = std::filesystem;

inline bool plain_directory(const fs::path &path)
{
#ifdef _WIN32
    const auto attrs = boost::winapi::GetFileAttributesW(path.c_str());
    return attrs != boost::winapi::INVALID_FILE_ATTRIBUTES_ &&
           (attrs & boost::winapi::FILE_ATTRIBUTE_DIRECTORY_) &&
           !(attrs & boost::winapi::FILE_ATTRIBUTE_REPARSE_POINT_);
#else
    std::error_code ec;
    return fs::is_directory(fs::symlink_status(path, ec));
#endif
}

inline bool extract(mz_zip_archive &zip, mz_uint index, const std::string &root, const std::string &name)
{
    if (root.empty() || !safe_path(name) || name.find('\\') != name.npos)
        return false;
    try {
        fs::path parent = fs::u8path(root);
#ifdef _WIN32
        // Extend only the trusted output root. All components appended below
        // have already been validated and are checked for reparse points.
        parent = fs::absolute(parent).lexically_normal().make_preferred();
        const auto &base = parent.native();
        if (base.compare(0, 4, L"\\\\?\\") != 0) {
            if (base.compare(0, 2, L"\\\\") == 0)
                parent = L"\\\\?\\UNC\\" + base.substr(2);
            else
                parent = L"\\\\?\\" + base;
        }
#endif
        const fs::path relative = fs::u8path(name);
        if (!plain_directory(parent) || relative.has_root_path())
            return false;
        for (const auto &part : relative.parent_path()) {
            parent /= part;
            fs::create_directory(parent);
            if (!plain_directory(parent))
                return false;
        }
        const fs::path target = parent / relative.filename();
        const auto status = fs::symlink_status(target);
        if (fs::exists(status) && !fs::is_regular_file(status))
            return false;

        // Never truncate through a pre-existing link. Publish only after miniz
        // has verified the data and the output stream closed successfully.
        fs::path staging = target;
        staging += ".part";
#ifdef _WIN32
        std::FILE *file = _wfopen(staging.c_str(), L"wbx");
#else
        std::FILE *file = std::fopen(staging.c_str(), "wbx");
#endif
        if (!file)
            return false;
        const bool extracted = mz_zip_reader_extract_to_cfile(&zip, index, file, 0);
        const bool closed = std::fclose(file) == 0;
        std::error_code ec;
        if (extracted && closed) {
            fs::rename(staging, target, ec);
            if (!ec)
                return true;
        }
        fs::remove(staging, ec);
    } catch (const fs::filesystem_error &) {
        return false;
    }
    return false;
}

} // namespace Slic3r::ThreeMFArchive
