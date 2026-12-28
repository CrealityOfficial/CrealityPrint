#include "CloudFileDownload.hpp"
#include "slic3r/Utils/Http.hpp"
#include <fstream>
#include <array>
#include <zlib.h>
#include <sstream>
#include <boost/log/trivial.hpp>
#include <boost/log/core.hpp>

namespace Slic3r { namespace GUI { namespace CloudFileDownload {
namespace fs = std::filesystem;

namespace {
std::string diagnostic_url(const std::string& url)
{
    auto result = url.substr(0, url.find_first_of("?#"));
    const auto authority = result.find("://");
    if (authority != std::string::npos) {
        const auto at = result.find('@', authority + 3);
        const auto slash = result.find('/', authority + 3);
        if (at != std::string::npos && (slash == std::string::npos || at < slash))
            result.erase(authority + 3, at - authority - 2);
    }
    return result;
}

void record_response(nlohmann::json& diagnostic, const std::string& headers, const std::string& body)
{
    std::istringstream lines(headers);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.compare(0, 5, "HTTP/") == 0) {
            // Redirect/proxy headers precede the final response; retain its fields only.
            for (const auto* key : {"content-length", "content-type", "content-encoding"}) diagnostic.erase(key);
            diagnostic["httpResponse"] = line;
            continue;
        }
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        const auto key = lower(line.substr(0, colon));
        if (key == "content-length" || key == "content-type" || key == "content-encoding") {
            const auto value = line.find_first_not_of(" \t", colon + 1);
            diagnostic[key] = value == std::string::npos ? "" : line.substr(value);
        }
    }
    diagnostic["receivedBytes"] = body.size();
    const bool gzip = body.size() >= 2 && static_cast<unsigned char>(body[0]) == 0x1f &&
                                        static_cast<unsigned char>(body[1]) == 0x8b;
    diagnostic["gzipMagic"] = gzip;
    if (gzip && body.size() >= 18) {
        std::uint32_t original_size = 0;
        for (size_t index = 0; index < 4; ++index)
            original_size |= std::uint32_t(static_cast<unsigned char>(body[body.size() - 4 + index])) << (8 * index);
        // This footer is a diagnostic hint until zlib verifies the stream and CRC.
        diagnostic["gzipOriginalBytesHint"] = original_size;
    }
}
} // namespace

Task::Task(Request request, fs::path directory, std::map<std::string, std::string> headers)
    : m_request(std::move(request)), m_directory(std::move(directory)), m_headers(std::move(headers))
{}
Task::~Task() { cancel(); wait(); }
void Task::start() { m_worker = std::thread([this] { run(); }); }
void Task::cancel() { m_cancel = true; }
void Task::wait() { if (m_worker.joinable()) m_worker.join(); }
Progress Task::progress() const { std::lock_guard<std::mutex> lock(m_mutex); return m_progress; }
void Task::finish(State state, const std::string& error)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_progress.state = state;
    m_progress.error = error;
    if (state == State::Completed) m_progress.percent = 100;
}

void Task::run()
{
    fs::path temporary;
    nlohmann::json diagnostic = {{"command", m_request.open_slice ? "slice_download_start" : "model_download"},
                                 {"sequence_id", m_request.sequence_id}};
    try {
        if (m_directory.empty() || !m_directory.is_absolute()) throw std::runtime_error("Download directory must be absolute");
        fs::create_directories(m_directory);
        const bool compressed_slice = m_request.open_slice && extension(m_request.files.front().filename) == ".gcode.gz";
        for (size_t index = 0; index < m_request.files.size(); ++index) {
            if (m_cancel) { finish(State::Cancelled); return; }
            const auto& file = m_request.files[index];
            diagnostic["file"] = {{"name", file.filename}, {"fileId", file.id}, {"size", file.size},
                                  {"url", diagnostic_url(file.url)}};
            diagnostic.erase("response");
            auto& response = diagnostic["response"] = nlohmann::json::object();
            const auto filename = fs::u8path(file.filename);
            auto target = m_directory / filename;
            size_t suffix = 1;
            const auto ext = extension(file.filename);
            const auto stem = file.filename.substr(0, file.filename.size() - ext.size());
            while (fs::exists(target) || fs::exists(fs::path(target.native() + fs::path(".download").native()))) {
                target = m_directory / fs::u8path(stem + " (" + std::to_string(suffix++) + ")" + ext);
            }
            temporary = fs::path(target.native() + fs::path(".download").native());
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_progress.file_index = index;
            }
            bool completed = false;
            std::string error;
            std::string response_headers;
            auto http = Http::get(file.url);
            for (const auto& header : m_headers) http.header(header.first, header.second);
            http.timeout_connect(15).timeout_max(1800).size_limit(size_t(1024) * 1024 * 1024)
                .on_progress([this, index, compressed_slice](Http::Progress progress, bool& cancel) {
                    if (m_cancel) { cancel = true; return; }
                    const double part = progress.dltotal == 0 ? 0.0 : std::min(1.0, double(progress.dlnow) / progress.dltotal);
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_progress.percent = std::min(99, int((compressed_slice ? 90.0 : 100.0) * (index + part) / m_request.files.size()));
                })
                .on_header_callback([&response_headers](std::string headers) { response_headers = std::move(headers); })
                .on_error([&](std::string body, std::string detail, unsigned status) {
                    record_response(response, response_headers, body);
                    error = status ? "HTTP " + std::to_string(status) : detail;
                    if (error.empty()) error = "Download failed";
                })
                .on_complete([&](std::string body, unsigned status) {
                    if (m_cancel) return;
                    record_response(response, response_headers, body);
                    response["httpStatus"] = status;
                    // Slice metadata can describe the original G-code; verify it
                    // against compressed/decompressed sizes after gzip integrity checks.
                    if (!compressed_slice && file.size != 0 && file.size != body.size()) {
                        error = "Downloaded file size does not match size (expected " + std::to_string(file.size) +
                                " bytes, received " + std::to_string(body.size()) + " bytes)";
                        return;
                    }
                    std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
                    if (!stream) { error = "Cannot create download file"; return; }
                    stream.write(body.data(), static_cast<std::streamsize>(body.size()));
                    stream.close();
                    if (!stream) { error = "Cannot write download file"; return; }
                    if (m_cancel) return;
                    // Publish completion only after the complete file has been closed and renamed.
                    fs::rename(temporary, target);
                    m_paths.push_back(target);
                    temporary.clear();
                    completed = true;
                }).perform_sync();
            if (m_cancel) {
                if (!temporary.empty()) fs::remove(temporary);
                finish(State::Cancelled);
                return;
            }
            if (!completed) throw std::runtime_error(file.filename + ": " + (error.empty() ? "Download did not complete" : error));
        }
        if (m_request.open_slice) {
            if (compressed_slice) decompress_slice(m_paths.front());
            else m_slice_path = m_paths.front();
        }
        finish(m_cancel ? State::Cancelled : State::Completed);
    } catch (const std::exception& e) {
        std::error_code ignored;
        if (!temporary.empty()) fs::remove(temporary, ignored);
        if (!m_cancel) {
            diagnostic["error"] = e.what();
            // Errors remain visible at the default Release log level. Do not log
            // signed URL queries, request headers, response cookies, or file contents.
            BOOST_LOG_TRIVIAL(error) << "CloudFileDownload failed: " << diagnostic.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            boost::log::core::get()->flush();
        }
        finish(m_cancel ? State::Cancelled : State::Failed, e.what());
    }
}


// Keep decompression on the download worker, including cancellation and size limits.
void Task::decompress_slice(const fs::path& archive)
{
    fs::path temporary;
    try {
        const auto filename = archive.stem(); // model.gcode.gz -> model.gcode
        auto target = archive.parent_path() / filename;
        for (size_t suffix = 1; fs::exists(target) || fs::exists(fs::path(target.native() + fs::path(".download").native())); ++suffix)
            target = archive.parent_path() / fs::u8path(filename.stem().u8string() + " (" + std::to_string(suffix) + ")" + filename.extension().u8string());
        temporary = fs::path(target.native() + fs::path(".download").native());
        std::ifstream source(archive, std::ios::binary);
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!source || !output) throw std::runtime_error("Cannot open compressed G-code files");
        z_stream stream {};
        if (inflateInit2(&stream, MAX_WBITS + 16) != Z_OK)
            throw std::runtime_error("Cannot initialize G-code decompression");
        struct InflateGuard {
            z_stream& stream;
            ~InflateGuard() { inflateEnd(&stream); }
        } guard {stream};
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_progress.decompressing = true;
            m_progress.percent = 90;
        }
        std::array<unsigned char, 64 * 1024> compressed;
        std::array<unsigned char, 64 * 1024> buffer;
        std::uint64_t extracted = 0;
        std::uint64_t read = 0;
        bool complete = false;
        bool source_eof = false;
        const auto compressed_size = fs::file_size(archive);
        while (!m_cancel) {
            if (stream.avail_in == 0 && !source_eof) {
                source.read(reinterpret_cast<char*>(compressed.data()), compressed.size());
                const auto count = source.gcount();
                if (source.bad()) throw std::runtime_error("Cannot read compressed G-code");
                source_eof = source.eof();
                read += static_cast<std::uint64_t>(count);
                stream.next_in = compressed.data();
                stream.avail_in = static_cast<uInt>(count);
            }
            stream.next_out = buffer.data();
            stream.avail_out = static_cast<uInt>(buffer.size());
            const int status = inflate(&stream, Z_NO_FLUSH);
            if (status != Z_OK && status != Z_STREAM_END)
                throw std::runtime_error(source_eof && stream.avail_in == 0 ? "Truncated compressed G-code" : "Invalid compressed G-code");
            const auto count = buffer.size() - stream.avail_out;
            extracted += count;
            if (extracted > std::uint64_t(1024) * 1024 * 1024) throw std::runtime_error("Decompressed G-code exceeds the file size limit");
            output.write(reinterpret_cast<const char*>(buffer.data()), count);
            if (!output) throw std::runtime_error("Cannot write decompressed G-code");
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_progress.percent = compressed_size == 0 ? 99 :
                    std::min(99, 90 + int(10.0 * (read - stream.avail_in) / compressed_size));
            }
            if (status == Z_STREAM_END) {
                if (stream.avail_in != 0 || source.peek() != std::char_traits<char>::eof())
                    throw std::runtime_error("Unexpected data following compressed G-code");
                complete = true;
                break;
            }
        }
        if (!m_cancel && (!complete || extracted == 0)) throw std::runtime_error("Invalid or empty compressed G-code");
        const auto expected_size = m_request.files.front().size;
        if (!m_cancel && expected_size != 0 && expected_size != compressed_size && expected_size != extracted)
            throw std::runtime_error("G-code size does not match size (expected " + std::to_string(expected_size) +
                                     " bytes, compressed " + std::to_string(compressed_size) +
                                     " bytes, decompressed " + std::to_string(extracted) + " bytes)");
        output.close();
        if (!output) throw std::runtime_error("Cannot finish writing decompressed G-code");
        if (m_cancel) {
            fs::remove(temporary);
            return;
        }
        fs::rename(temporary, target);
        temporary.clear();
        m_slice_path = target;
    } catch (...) {
        std::error_code ignored;
        if (!temporary.empty()) fs::remove(temporary, ignored);
        throw;
    }
}

}}} // namespace Slic3r::GUI::CloudFileDownload
