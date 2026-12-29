#ifndef slic3r_CloudFileDownload_hpp_
#define slic3r_CloudFileDownload_hpp_

#include "nlohmann/json.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace Slic3r { namespace GUI { namespace CloudFileDownload {

// Keep route registration and request validation on the same protocol names.
inline const std::vector<std::string>& commands()
{
    static const std::vector<std::string> names {"stl_download_start", "download_file_command", "slice_download_start"};
    return names;
}

inline std::string lower(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return value;
}

inline std::string decode_url_path(const std::string& value)
{
    std::string result;
    auto hex = [](unsigned char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%' && i + 2 < value.size() && hex(value[i + 1]) >= 0 && hex(value[i + 2]) >= 0) {
            result += char(hex(value[i + 1]) * 16 + hex(value[i + 2]));
            i += 2;
        } else {
            result += value[i]; // A plus in a URL path is a literal plus.
        }
    }
    return result;
}

inline std::string extension(const std::string& filename)
{
    const auto normalized = lower(filename);
    for (const auto* compound : {".gcode.gz", ".gcode.3mf"}) {
        const std::string suffix(compound);
        if (normalized.size() >= suffix.size() && normalized.compare(normalized.size() - suffix.size(), suffix.size(), suffix) == 0)
            return suffix;
    }
    const auto slash = filename.find_last_of("/\\");
    const auto dot = filename.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash) || dot + 1 == filename.size())
        return {};
    const auto ext = lower(filename.substr(dot));
    if (ext.size() > 16 || !std::all_of(ext.begin() + 1, ext.end(), [](unsigned char c) { return std::isalnum(c); }))
        return {};
    return ext;
}

inline std::string safe_filename(std::string name)
{
    for (char& c : name)
        if (static_cast<unsigned char>(c) < 32 || std::string("<>:\"/\\|?*").find(c) != std::string::npos)
            c = '_';
    while (!name.empty() && (name.back() == '.' || name.back() == ' ')) name.pop_back();
    if (name.empty() || name == "." || name == "..") name = "download";
    const auto base = lower(name.substr(0, name.find('.')));
    if (base == "con" || base == "prn" || base == "aux" || base == "nul" ||
        (base.size() == 4 && (base.substr(0, 3) == "com" || base.substr(0, 3) == "lpt") && base[3] >= '1' && base[3] <= '9'))
        name.insert(name.begin(), '_');
    if (name.size() > 200) throw std::invalid_argument("File name is too long");
    return name;
}

// UI-thread path reservations also protect simultaneous WebView downloads.
class BrowserDownloadPaths {
public:
    std::filesystem::path reserve(const std::filesystem::path& directory,
                                  const std::filesystem::path& suggested)
    {
        namespace fs = std::filesystem;
        if (directory.empty()) throw std::invalid_argument("Download directory is empty");
        const auto folder = fs::absolute(directory).lexically_normal();
        fs::create_directories(folder);
        if (!fs::is_directory(folder)) throw std::invalid_argument("Download path is not a directory");
        const auto filename = fs::u8path(safe_filename(suggested.filename().u8string()));
        const auto ext = extension(filename.u8string());
        const auto stem = filename.u8string().substr(0, filename.u8string().size() - ext.size());
        auto candidate = folder / filename;
        for (size_t suffix = 1; fs::exists(candidate) || m_reserved.count(key(candidate)); ++suffix) {
            candidate = folder / fs::u8path(stem + " (" + std::to_string(suffix) + ")" + ext);
        }
        m_reserved.insert(key(candidate));
        return candidate;
    }
    void release(const std::filesystem::path& path) { m_reserved.erase(key(path)); }
private:
    static std::string key(const std::filesystem::path& path) { return lower(path.generic_u8string()); }
    std::set<std::string> m_reserved;
};

inline std::string text_field(const nlohmann::json& object, const char* key)
{
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) return {};
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number_integer() || it->is_number_unsigned()) return it->dump();
    throw std::invalid_argument(std::string(key) + " must be a string or integer");
}

struct File {
    std::string id;
    std::string url;
    std::string filename;
    std::uint64_t size {0}; // Zero or absent means unknown size.
    bool is_importable() const {
        const auto ext = extension(filename);
        // The shared Import workflow decides whether a 3MF is a project,
        // geometry, configuration, or sliced toolpaths.
        return ext == ".stl" || ext == ".obj" || ext == ".3mf" || ext == ".gcode.3mf" || ext == ".amf" ||
               ext == ".step" || ext == ".stp" || ext == ".ply" || ext == ".off" ||
               ext == ".svg" || ext == ".cxprj" || ext == ".glb" || ext == ".gltf" ||
               ext == ".fbx" || ext == ".oltp";
    }
    bool is_slice() const {
        const auto ext = extension(filename);
        return ext == ".gcode" || ext == ".gcode.gz";
    }
};

struct Request {
    bool open_slice {false};
    std::string user_id;
    std::string model_id;
    std::string name;
    nlohmann::json sequence_id;
    std::vector<File> files;
};

inline Request parse_request(const nlohmann::json& message)
{
    if (!message.is_object()) throw std::invalid_argument("Download request must be an object");
    const auto command = text_field(message, "command");
    const auto& supported = commands();
    if (std::find(supported.begin(), supported.end(), command) == supported.end())
        throw std::invalid_argument("Unsupported download command");
    Request result;
    result.open_slice = command == "slice_download_start";
    result.user_id = text_field(message, "userId");
    result.model_id = text_field(message, "modelId");
    result.name = text_field(message, "name");
    result.sequence_id = message.value("sequence_id", nlohmann::json(""));
    if (!message.contains("files")) throw std::invalid_argument("files is required");
    auto files = message["files"];
    if (result.open_slice && files.is_object()) files = nlohmann::json::array({files});
    if (!files.is_array() || files.empty()) throw std::invalid_argument("files must be a non-empty array");
    if (result.open_slice && files.size() != 1)
        throw std::invalid_argument("Only one G-code file can be opened at a time");
    std::set<std::string> ids;
    for (const auto& item : files) {
        if (!item.is_object()) throw std::invalid_argument("Each file must be an object");
        File file;
        file.id = text_field(item, "fileId");
        if (result.open_slice && file.id.empty()) file.id = text_field(item, "filekey");
        file.url = text_field(item, "url");
        if (file.id.empty() || !ids.insert(file.id).second)
            throw std::invalid_argument("fileId/filekey must be non-empty and unique within the batch");
        const auto scheme = lower(file.url.substr(0, file.url.find("://")));
        if ((scheme != "http" && scheme != "https") || file.url.find("://") == std::string::npos ||
            file.url.find_first_of("\r\n") != std::string::npos)
            throw std::invalid_argument("Download URL must use HTTP or HTTPS");
        const auto url_path = decode_url_path(file.url.substr(0, file.url.find_first_of("?#")));
        const auto url_name = url_path.substr(url_path.find_last_of("/\\") + 1);
        std::string name = text_field(item, "fileName");
        if (result.open_slice && name.empty()) name = text_field(item, "name");
        if (name.empty()) name = url_name;
        std::string ext = text_field(item, "fileFormat");
        if (!ext.empty()) {
            if (ext.front() != '.') ext.insert(ext.begin(), '.');
            ext = lower(ext);
            if (extension("file" + ext) != ext) throw std::invalid_argument("Invalid fileFormat");
        } else if (extension(name).empty()) {
            ext = extension(url_name);
        }
        const auto normalized_name = lower(name);
        if (!ext.empty() && (normalized_name.size() < ext.size() ||
            normalized_name.compare(normalized_name.size() - ext.size(), ext.size(), ext) != 0)) name += ext;
        file.filename = safe_filename(name);
        if (result.open_slice && !file.is_slice())
            throw std::invalid_argument("slice_download_start requires a .gcode or .gcode.gz file");
        if (item.contains("size") && !item["size"].is_null()) {
            const auto& size = item["size"];
            if ((!size.is_number_integer() && !size.is_number_unsigned()) ||
                (size.is_number_integer() && !size.is_number_unsigned() && size.get<std::int64_t>() < 0))
                throw std::invalid_argument("size must be a non-negative byte count");
            file.size = size.get<std::uint64_t>();
        }
        result.files.push_back(std::move(file));
    }
    return result;
}

enum class State { Downloading, Completed, Failed, Cancelled };
struct Progress {
    State state {State::Downloading};
    int percent {0};
    size_t file_index {0};
    bool decompressing {false};
    std::string error;
};

// Only worker-owned data touches the network/filesystem. Snapshots are copied under a mutex.
class Task {
public:
    Task(Request request, std::filesystem::path directory, std::map<std::string, std::string> headers);
    ~Task();
    void start();
    void cancel();
    Progress progress() const;
    const std::vector<std::filesystem::path>& paths() const { return m_paths; } // After a terminal snapshot / join.
    void wait();
    const std::filesystem::path& slice_path() const { return m_slice_path; } // After a terminal snapshot / join.
private:
    void run();
    void decompress_slice(const std::filesystem::path& archive);
    void finish(State state, const std::string& error = {});
    Request m_request;
    std::filesystem::path m_directory;
    std::map<std::string, std::string> m_headers;
    std::vector<std::filesystem::path> m_paths;
    std::filesystem::path m_slice_path;
    mutable std::mutex m_mutex;
    Progress m_progress;
    std::atomic<bool> m_cancel {false};
    std::thread m_worker;
};

}}} // namespace Slic3r::GUI::CloudFileDownload
#endif
