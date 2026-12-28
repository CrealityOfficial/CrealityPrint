#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "GCodeExportBuffer.hpp"
#include "GCodeExportWriteTask.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/cstdio.hpp>
#ifdef _WIN32
#include <boost/nowide/convert.hpp>
#include <windows.h>
#endif
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace Slic3r {

GCodeExportWriteTask::SharedState::SharedState(std::string path)
    : final_path(std::move(path)),
      temporary_path(final_path + ".export-" +
                     boost::filesystem::unique_path("%%%%%%%%-%%%%%%%%").string() + ".tmp"),
      future(completion.get_future().share())
{
}

GCodeExportWriteTask::GCodeExportWriteTask(std::string final_path)
    : state_(std::make_shared<SharedState>(std::move(final_path)))
{
}

std::shared_ptr<GCodeExportWriteTask> GCodeExportWriteTask::start(
    std::string text, std::string final_path)
{
    return start(std::make_shared<const std::string>(std::move(text)), std::move(final_path));
}

std::shared_ptr<GCodeExportWriteTask> GCodeExportWriteTask::start(
    std::shared_ptr<const std::string> text, std::string final_path)
{
    if (!text)
        throw std::invalid_argument("G-code publication requires completed text");
    auto result = std::shared_ptr<GCodeExportWriteTask>(
        new GCodeExportWriteTask(std::move(final_path)));
    // Capture shared state, not the task object. Its destructor may safely join
    // without the worker retaining the last reference to its own thread owner.
    result->worker_ = std::thread(&GCodeExportWriteTask::run, result->state_, std::move(text));
    return result;
}

std::shared_ptr<GCodeExportWriteTask> GCodeExportWriteTask::start(
    std::shared_ptr<const GCodeExportPieces> pieces, std::string final_path)
{
    if (!pieces)
        throw std::invalid_argument("G-code publication requires completed text");
    auto result = std::shared_ptr<GCodeExportWriteTask>(
        new GCodeExportWriteTask(std::move(final_path)));
    result->worker_ = std::thread(&GCodeExportWriteTask::run_pieces, result->state_, std::move(pieces));
    return result;
}

GCodeExportWriteTask::~GCodeExportWriteTask()
{
    if (worker_.joinable())
        worker_.join();
}

void GCodeExportWriteTask::wait() const
{
    state_->future.get();
}

bool GCodeExportWriteTask::ready() const
{
    return state_->future.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

bool GCodeExportWriteTask::wait_for(std::chrono::milliseconds timeout) const
{
    return state_->future.wait_for(timeout) == std::future_status::ready;
}

bool GCodeExportWriteTask::cancel()
{
    std::lock_guard<std::mutex> lock(state_->publish_mutex);
    if (state_->published)
        return false;
    state_->cancelled = true;
    return true;
}

const std::string& GCodeExportWriteTask::final_path() const noexcept
{
    return state_->final_path;
}

void GCodeExportWriteTask::check_cancelled(const std::shared_ptr<SharedState>& state)
{
    std::lock_guard<std::mutex> lock(state->publish_mutex);
    if (state->cancelled)
        throw std::runtime_error("G-code file publication cancelled");
}

void GCodeExportWriteTask::write_file(const std::shared_ptr<SharedState>& state,
                                     const std::string& text)
{
    check_cancelled(state);
    FILE* file = boost::nowide::fopen(state->temporary_path.c_str(), "wb");
    if (!file)
        throw std::system_error(errno, std::generic_category(),
                                "Cannot create G-code export temporary file");
    try {
        constexpr size_t chunk_size = 1024 * 1024;
        for (size_t position = 0; position < text.size();) {
            check_cancelled(state);
            const size_t size = std::min(chunk_size, text.size() - position);
            if (std::fwrite(text.data() + position, 1, size, file) != size || std::ferror(file))
                throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                        "Cannot write G-code export");
            position += size;
        }
        if (std::fflush(file) != 0)
            throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                    "Cannot flush G-code export");
        const int close_result = std::fclose(file);
        file = nullptr;
        if (close_result != 0)
            throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                    "Cannot close G-code export");
    } catch (...) {
        if (file)
            std::fclose(file);
        throw;
    }
}

void GCodeExportWriteTask::publish_file(const SharedState& state)
{
    // Both names are in the same directory. Never delete/move the previous
    // destination out of the way before attempting the final replacement.
#ifdef _WIN32
    const std::wstring source = boost::nowide::widen(state.temporary_path);
    const std::wstring target = boost::nowide::widen(state.final_path);
    if (!::MoveFileExW(source.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING))
        throw std::system_error(static_cast<int>(::GetLastError()), std::system_category(),
                                "Cannot publish G-code export to " + state.final_path);
#else
    if (std::rename(state.temporary_path.c_str(), state.final_path.c_str()) != 0)
        throw std::system_error(errno, std::generic_category(),
                                "Cannot publish G-code export to " + state.final_path);
#endif
}

void GCodeExportWriteTask::write_pieces(const std::shared_ptr<SharedState>& state,
                                       const GCodeExportPieces& pieces)
{
    check_cancelled(state);
    FILE* file = boost::nowide::fopen(state->temporary_path.c_str(), "wb");
    if (!file)
        throw std::system_error(errno, std::generic_category(),
                                "Cannot create G-code export temporary file");
    try {
        constexpr size_t chunk_size = 1024 * 1024;
        size_t since_check = 0;
        for (const GCodeExportPieces::Piece& piece : pieces.pieces) {
            if (piece.block >= pieces.blocks.size())
                throw std::logic_error("G-code export piece is outside its blocks");
            const std::string& bytes = pieces.blocks[piece.block].bytes;
            if (piece.begin > bytes.size() || piece.size > bytes.size() - piece.begin)
                throw std::logic_error("G-code export piece is outside its block");
            size_t offset = 0;
            while (offset < piece.size) {
                if (since_check >= chunk_size) {
                    check_cancelled(state);
                    since_check = 0;
                }
                const size_t size = std::min(chunk_size - since_check, piece.size - offset);
                if (std::fwrite(bytes.data() + piece.begin + offset, 1, size, file) != size || std::ferror(file))
                    throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                            "Cannot write G-code export");
                offset += size;
                since_check += size;
            }
        }
        if (std::fflush(file) != 0)
            throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                    "Cannot flush G-code export");
        const int close_result = std::fclose(file);
        file = nullptr;
        if (close_result != 0)
            throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                    "Cannot close G-code export");
    } catch (...) {
        if (file)
            std::fclose(file);
        throw;
    }
}

void GCodeExportWriteTask::run_pieces(std::shared_ptr<SharedState> state,
                                     std::shared_ptr<const GCodeExportPieces> pieces) noexcept
{
    try {
        write_pieces(state, *pieces);
        {
            std::lock_guard<std::mutex> lock(state->publish_mutex);
            if (state->cancelled)
                throw std::runtime_error("G-code file publication cancelled");
            publish_file(*state);
            state->published = true;
        }
        state->completion.set_value();
    } catch (...) {
        const auto failure = std::current_exception();
        boost::nowide::remove(state->temporary_path.c_str());
        state->completion.set_exception(failure);
    }
}

void GCodeExportWriteTask::run(std::shared_ptr<SharedState> state, std::shared_ptr<const std::string> text) noexcept
{
    try {
        write_file(state, *text);
        {
            std::lock_guard<std::mutex> lock(state->publish_mutex);
            if (state->cancelled)
                throw std::runtime_error("G-code file publication cancelled");
            publish_file(*state);
            state->published = true;
        }
        state->completion.set_value();
    } catch (...) {
        const auto failure = std::current_exception();
        boost::nowide::remove(state->temporary_path.c_str());
        state->completion.set_exception(failure);
    }
}

} // namespace Slic3r
