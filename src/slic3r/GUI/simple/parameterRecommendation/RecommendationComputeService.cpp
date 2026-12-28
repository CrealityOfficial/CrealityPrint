#include "RecommendationComputeService.hpp"
#include "RecommendationComputeClient.hpp"
#include "RecommendationComputeTask.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "libslic3r/Utils.hpp"
#include <boost/filesystem.hpp>
#include <wx/stdpaths.h>
#include <wx/utils.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

namespace Slic3r { namespace GUI { namespace ParameterRecommendation {
using json = nlohmann::json;
namespace fs = boost::filesystem;
namespace {
json unavailable(const std::string& reason) { return {{"status", "unavailable"}, {"reason", reason}}; }
fs::path local_path(const char* variable, const fs::path& fallback)
{
    wxString value;
    if (!wxGetEnv(variable, &value) || value.empty()) return fallback;
#ifdef _WIN32
    return fs::path(value.ToStdWstring());
#else
    return fs::path(value.ToStdString());
#endif
}
bool same_identity(const json& actual, const json& expected)
{
    if (!actual.is_object()) return false;
    for (const char* key : {"request_id", "scope", "plate_id", "project_revision", "config_revision", "pose_revision"})
        if (!actual.contains(key) || actual[key] != expected.at(key)) return false;
    return true;
}

struct Session {
    json event, snapshot, capture_args, context, identity, ack, result;
    fs::path root, executable;
    std::atomic<bool> cancelled{false}, terminal{false};
    std::mutex queue_mutex;
    std::condition_variable changed;
    std::deque<std::function<void()>> jobs;
    bool closing = false;
    std::string stop_id;
    std::unique_ptr<RecommendationComputeClient> client;
    std::thread worker;

    Session() : worker([this] {
        while (true) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock{this->queue_mutex};
                changed.wait(lock, [this] { return closing || !this->jobs.empty(); });
                if (closing) break;
                job = std::move(this->jobs.front()); this->jobs.pop_front();
            }
            job();
        }
        close_client();
    }) {}
    ~Session()
    {
        cancelled = true;
        { std::lock_guard<std::mutex> lock{this->queue_mutex}; closing = true; this->jobs.clear(); }
        changed.notify_one();
        if (worker.joinable()) worker.join();
    }
    void post(std::function<void()> job)
    {
        { std::lock_guard<std::mutex> lock{this->queue_mutex}; this->jobs.push_back(std::move(job)); }
        changed.notify_one();
    }
    void close_client()
    {
        if (!client) return;
        try { client->close(); } catch (...) {}
        client.reset();
    }
    void invalidate()
    {
        cancelled = true;
    }
};
}

struct RecommendationComputeService::Impl {
    std::unordered_map<std::string, std::unique_ptr<Session>> sessions;
    std::set<std::string> stopped_before_start;
    fs::path state_root;

    Impl() : state_root(fs::path(Slic3r::data_dir()) / "recommendation-compute" / fs::unique_path("session-%%%%%%%%-%%%%%%%%")) {}
    ~Impl()
    {
        for (auto& entry : sessions) entry.second->invalidate();
        sessions.clear();
    }
    void handle(const json& args, Reply reply)
    {
        if (!wxIsMainThread()) throw std::logic_error("Calculation dispatch must run on the GUI thread");
        const auto operation = args.at("operation").get<std::string>();
        const auto event = args.at("event");
        const auto id = event.at("request_id").get<std::string>();
        if (id.empty() || id.size() > 80 || id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            throw std::invalid_argument("Invalid calculation identity");
        if (operation == "start") {
            if (stopped_before_start.count(id)) { reply(unavailable("Calculation stopped before start")); return; }
            if (sessions.count(id)) {
                auto* task = sessions.at(id).get();
                if (task->event != event || task->snapshot != args.at("snapshot")) throw std::invalid_argument("Replayed calculation changed its input");
                task->post([task, reply] { reply(task->terminal ? unavailable("Calculation already ended") : task->ack); });
                return;
            }
            // Keep completed identities for deduplication; bound all retained state.
            if (sessions.size() + stopped_before_start.size() >= 128) throw std::runtime_error("Calculation session capacity reached; reopen the AI panel");
            size_t active = 0;
            for (const auto& item : sessions) if (!item.second->terminal) ++active;
            if (active >= 4) throw std::runtime_error("Too many active local calculations");
            auto session = std::make_unique<Session>();
            auto* task = session.get();
            task->event = event; task->identity = event.at("data").at("identity");
            if (task->identity.at("request_id") != id) throw std::invalid_argument("Calculation identity mismatch");
            task->snapshot = args.at("snapshot"); task->capture_args = args.at("capture_args");
            task->root = state_root / fs::unique_path("task-%%%%%%%%");
            try {
                const auto& request = event.at("module_input");
                std::vector<InstanceTarget> targets;
                for (const auto& item : request.at("objects").items()) {
                    const auto& native = task->snapshot.at("objects").at(item.key());
                    targets.push_back({item.key(), native.at("object_uid"), native.at("instance_uid")});
                }
                auto* plater = wxGetApp().plater();
                if (!plater) throw std::runtime_error("No project available for calculation");
                task->context = capture_calculation_context(*plater, request, targets,
                    task->snapshot.at("plate_index").get<int>(), task->root / "snapshot");
                if (!same_identity(task->context.at("identity"), task->identity)) throw std::invalid_argument("Calculation snapshot identity mismatch");
            } catch (const std::exception& error) {
                task->ack = unavailable(error.what()); task->terminal = true;
                sessions.emplace(id, std::move(session)); reply(task->ack); return;
            }
#ifdef _WIN32
            const fs::path executable(wxStandardPaths::Get().GetExecutablePath().ToStdWstring());
#else
            const fs::path executable(wxStandardPaths::Get().GetExecutablePath().ToStdString());
#endif
            const auto component = local_path("CREALITY_RECOMMENDATION_COMPONENT", executable.parent_path() / "ai_parameter_recommendation");
#ifdef _WIN32
            task->executable = component / "ai_parameter_calculation_worker.exe";
#else
            task->executable = component / "ai_parameter_calculation_worker";
#endif
            sessions.emplace(id, std::move(session));
            task->post([task, reply] {
                try {
                    if (task->cancelled) throw std::runtime_error("Local calculation stopped before startup; recommendation remains active");
                    task->client = std::make_unique<RecommendationComputeClient>(task->executable, task->root / "worker");
                    const auto caps = task->client->capabilities();
                    const auto& data = task->event.at("data");
                    const auto versions = data.value("accepted_algorithm_versions", json::array());
                    const auto version = caps.value("algorithm_version", std::string());
                    const bool version_accepted = data.value("algorithm_version_policy", std::string()) == "record_only" ||
                        (versions.is_array() && std::find(versions.begin(), versions.end(), version) != versions.end());
                    if (caps.value("protocol", std::string()) != "local-compute.v3" || caps.value("runtime", std::string()) != "cpp17" ||
                        caps.value("cloud_AI", true) || caps.value("local_fusion", true) ||
                        data.at("accepted_local_protocol") != "local-compute.v3" || !version_accepted)
                        throw std::runtime_error("Local calculation capabilities are incompatible with the cloud request");
                    if (task->cancelled) throw std::runtime_error("Local calculation stopped during startup; recommendation remains active");
                    task->ack = task->client->start(task->event.at("module_input"), task->event.at("data").at("compute_plan"), task->context);
                    if (!same_identity(task->ack, task->identity) || task->ack.value("local_task_id", std::string()) != task->identity.at("request_id"))
                        throw std::runtime_error("Local calculation ACK identity mismatch");
                } catch (const std::exception& error) {
                    task->ack = unavailable(error.what()); task->close_client(); task->terminal = true;
                }
                reply(task->ack);
            });
            return;
        }
        if (operation != "stop" && operation != "cancel" && operation != "status") throw std::invalid_argument("Unknown calculation operation");
        if (!sessions.count(id)) {
            if (operation == "status") { reply(unavailable("Unknown calculation request")); return; }
            if (stopped_before_start.size() >= 128) throw std::runtime_error("Calculation identity capacity reached");
            stopped_before_start.insert(id);
            reply(unavailable("No calculation was started for this request")); return;
        }
        auto* task = sessions.at(id).get();
        if (task->snapshot != args.at("snapshot")) throw std::invalid_argument("Calculation command snapshot mismatch");
        if (operation == "cancel") {
            task->invalidate();
            task->post([task, reply] {
                if (task->result.empty()) {
                    task->result = unavailable("Local calculation stopped by caller; recommendation remains active");
                    if (task->client) {
                        try {
                            const auto stopped = task->client->cancel(task->identity.at("request_id"), "local_cleanup_requested");
                            if (stopped.contains("local_result")) task->result = stopped.at("local_result");
                        } catch (const std::exception& error) { task->result = unavailable(error.what()); }
                    }
                }
                task->terminal = true;
                reply(task->result);
                task->close_client();
            });
            return;
        }
        if (operation == "stop") {
            const auto& data = event.at("data");
            if (!same_identity(data, task->identity)) throw std::invalid_argument("Stop belongs to a different calculation");
            const auto stop = data.at("stop_event_id").get<std::string>();
            if (!task->stop_id.empty() && task->stop_id != stop) throw std::invalid_argument("Conflicting calculation stop identity");
            task->stop_id = stop;
            // Stop seals the authorized startup snapshot. A transient scene
            // read failure must not turn a normal stop into cancellation.
            task->post([task, data, reply] {
                if (!task->result.empty()) { reply(task->result); return; }
                try {
                    if (!task->client) task->result = task->ack.empty() ? unavailable("Local runtime unavailable") : task->ack;
                    else {
                        // The A2A coordinator owns the server report window. This RPC
                        // retains its own timeout; do not compare a remote epoch to this PC's clock.
                        task->result = task->client->stop_and_recommend(task->ack.at("local_task_id"), data.at("stop_event_id"), data.value("reason", std::string("ai_ready")));
                    }
                } catch (const std::exception& error) { task->result = unavailable(error.what()); }
                task->terminal = true;
                reply(task->result); // Send evidence promptly; worker shutdown may take longer.
                task->close_client();
            });
            return;
        }
        task->post([task, reply] {
            try { reply(task->client ? task->client->get_status(task->ack.at("local_task_id")) : task->result); }
            catch (const std::exception& error) { reply(unavailable(error.what())); }
        });
    }
};

RecommendationComputeService::RecommendationComputeService() : m_impl(new Impl) {}
RecommendationComputeService::~RecommendationComputeService() = default;
void RecommendationComputeService::Handle(const json& args, Reply reply)
{
    try { m_impl->handle(args, reply); }
    catch (const std::exception& error) { reply(unavailable(error.what())); }
}
}}}
