#ifndef slic3r_GCodeExportWriteTask_hpp_
#define slic3r_GCodeExportWriteTask_hpp_

#include "GCode/GCodeExportBuffer.hpp"

#include <future>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace Slic3r {

// Owns the final string until its file has been completely published. Starting
// this task does not wait for disk I/O. Every file consumer must call wait().
// The export owner must retain this handle and wait/cancel it before starting
// another export to the same destination or destroying the export context.
class GCodeExportWriteTask {
public:
    static std::shared_ptr<GCodeExportWriteTask> start(std::string text,
                                                      std::string final_path);
    // Shared immutable ownership lets protection reimport read while disk I/O
    // consumes the same final bytes. Neither side may mutate the payload.
    static std::shared_ptr<GCodeExportWriteTask> start(std::shared_ptr<const std::string> text,
                                                      std::string final_path);
    static std::shared_ptr<GCodeExportWriteTask> start(std::shared_ptr<const GCodeExportPieces> pieces,
                                                      std::string final_path);
    ~GCodeExportWriteTask();
    GCodeExportWriteTask(const GCodeExportWriteTask&) = delete;
    GCodeExportWriteTask& operator=(const GCodeExportWriteTask&) = delete;

    void wait() const; // Re-throws write, close, rename or cancellation failure.
    bool ready() const;
    bool wait_for(std::chrono::milliseconds timeout) const;
    bool cancel();    // False if publishing already completed.
    const std::string& final_path() const noexcept;

private:
    struct SharedState {
        explicit SharedState(std::string path);
        std::string final_path;
        std::string temporary_path;
        std::promise<void> completion;
        std::shared_future<void> future;
        // The same lock orders cancellation against rename, closing the
        // check-cancel/rename race. No Print, Result or GUI pointers live here.
        std::mutex publish_mutex;
        bool cancelled = false;
        bool published = false;
    };

    explicit GCodeExportWriteTask(std::string final_path);
    static void run(std::shared_ptr<SharedState> state, std::shared_ptr<const std::string> text) noexcept;
    static void run_pieces(std::shared_ptr<SharedState> state, std::shared_ptr<const GCodeExportPieces> pieces) noexcept;
    static void publish_file(const SharedState& state);
    static void check_cancelled(const std::shared_ptr<SharedState>& state);
    static void write_file(const std::shared_ptr<SharedState>& state,
                           const std::string& text);
    static void write_pieces(const std::shared_ptr<SharedState>& state,
                             const GCodeExportPieces& pieces);

    std::shared_ptr<SharedState> state_;
    std::thread worker_;
};

} // namespace Slic3r
#endif
