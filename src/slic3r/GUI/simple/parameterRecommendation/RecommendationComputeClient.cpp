#include "RecommendationComputeClient.hpp"
#include <boost/process.hpp>
#ifdef _WIN32
#include <boost/process/windows.hpp>
#include <boost/process/extend.hpp>
#include <windows.h>
#include <array>
#else
#include <boost/process/posix.hpp>
#include <unistd.h>
#endif
#include <condition_variable>
#include <algorithm>
#include <cctype>
#include <mutex>
#include <thread>
#include <stdexcept>

namespace Slic3r { namespace GUI { namespace ParameterRecommendation {
namespace bp = boost::process;
namespace fs = boost::filesystem;
using json = nlohmann::json;


#ifdef _WIN32
namespace {
// Whitelist the three redirected handles without changing handle inheritance
// across the GUI process. Boost's legacy limit_handles enumerates all system
// handles and can dereference end() when a redirected handle is not found.
struct CalculationChildHandles : bp::extend::handler {
    struct Storage {
        std::array<HANDLE, 3> handles{};
        LPPROC_THREAD_ATTRIBUTE_LIST attributes = nullptr;

        Storage()
        {
            SIZE_T size = 0;
            InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
            attributes = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, size));
            if (!attributes) throw std::bad_alloc();
            if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size)) {
                const auto error = GetLastError();
                HeapFree(GetProcessHeap(), 0, attributes);
                attributes = nullptr;
                throw std::system_error(error, std::system_category(), "Initialize calculation handles");
            }
        }
        ~Storage()
        {
            if (attributes) {
                DeleteProcThreadAttributeList(attributes);
                HeapFree(GetProcessHeap(), 0, attributes);
            }
        }
    };
    std::shared_ptr<Storage> storage;

    template<typename Executor> void on_setup(Executor& exec)
    {
        storage = std::make_shared<Storage>();
        storage->handles = {{exec.startup_info.hStdInput, exec.startup_info.hStdOutput, exec.startup_info.hStdError}};
        if (!UpdateProcThreadAttribute(storage->attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                storage->handles.data(), sizeof(storage->handles), nullptr, nullptr))
            throw std::system_error(GetLastError(), std::system_category(), "Restrict calculation handles");
        exec.startup_info_ex.lpAttributeList = reinterpret_cast<decltype(exec.startup_info_ex.lpAttributeList)>(storage->attributes);
        exec.set_startup_info_ex();
        exec.inherit_handles = true;
    }
};
}
#endif

struct RecommendationComputeClient::Impl {
    bp::opstream input;
    bp::ipstream output;
    std::unique_ptr<bp::child> child;
    std::thread reader;
    std::mutex call_mutex, reply_mutex;
    std::condition_variable changed;
    json reply;
    std::string failure;
    bool ready = false, ended = false, closed = false;
    uint64_t sequence = 0;

    Impl(const fs::path& worker_input, const fs::path& state_input,unsigned threads)
    {
        if(threads<1 || threads>16)throw std::invalid_argument("Calculation threads must be 1 to 16");
        const auto worker = fs::absolute(worker_input);
        const auto state = fs::absolute(state_input);
        const auto component = worker.parent_path();
        if (!fs::is_regular_file(worker) || !fs::is_regular_file(component / "assets/mesh_analysis.v1.json"))
            throw std::invalid_argument("AI parameter calculation runtime is not installed");
        fs::create_directories(state);
#ifdef _WIN32
        bp::wenvironment env(boost::this_process::wenvironment());
        std::vector<std::wstring> hidden;
#else
        bp::environment env(boost::this_process::environment());
        std::vector<std::string> hidden;
#endif
        // The calculation process has no reason to receive service credentials.
        for (const auto& entry : env) {
            const auto name = entry.get_name();
            std::string key;key.reserve(name.size());for(const auto c:name)key.push_back(c>=0 && c<=127?static_cast<char>(c):'?');
            std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            if (key.find("API_KEY") != std::string::npos || key.find("TOKEN") != std::string::npos ||
                key.find("SECRET") != std::string::npos || key.find("ACCESS_KEY") != std::string::npos) hidden.push_back(entry.get_name());
        }
        for (const auto& key : hidden) env.erase(key);
#ifdef _WIN32
        child = std::make_unique<bp::child>(worker.wstring(), bp::args(std::vector<std::wstring>{L"--state-dir", state.wstring(),L"--threads",std::to_wstring(threads)}),
            bp::start_dir(component.wstring()), env, bp::std_in < input, bp::std_out > output,
            bp::std_err > (state / "worker.stderr.log"), bp::windows::create_no_window, CalculationChildHandles{});
#else
        // Boost 1.84's POSIX pipe redirection omits stdout from the descriptors
        // reported to limit_handles. Keep the worker's JSON reply pipe open.
        child = std::make_unique<bp::child>(worker.string(), bp::args(std::vector<std::string>{"--state-dir", state.string(),"--threads",std::to_string(threads)}),
            bp::start_dir(component.string()), env, bp::std_in < input, bp::std_out > output, bp::std_err > (state / "worker.stderr.log"),
            bp::posix::fd.bind(STDOUT_FILENO, STDOUT_FILENO), bp::limit_handles);
#endif
        reader = std::thread([this] {
            try {
                std::string line;
                while (std::getline(output, line)) {
                    auto value = json::parse(line);
                    { std::lock_guard<std::mutex> lock(reply_mutex); reply = std::move(value); ready = true; }
                    changed.notify_all();
                }
            } catch (const std::exception& error) {
                std::lock_guard<std::mutex> lock(reply_mutex); failure = error.what();
            }
            { std::lock_guard<std::mutex> lock(reply_mutex); ended = true; }
            changed.notify_all();
        });
    }

    json call(const char* method, const json& params, std::chrono::seconds timeout)
    {
        std::lock_guard<std::mutex> serial(call_mutex);
        if (closed) throw std::runtime_error("Calculation client is closed");
        const auto id = ++sequence;
        { std::lock_guard<std::mutex> lock(reply_mutex); ready = false; }
        input << json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}}.dump() << '\n' << std::flush;
        if (!input) throw std::runtime_error("Calculation request pipe closed; do not retry automatically");
        std::unique_lock<std::mutex> lock(reply_mutex);
        if (!changed.wait_for(lock, timeout, [this] { return ready || ended; }))
            throw std::runtime_error("Calculation response timeout; outcome unknown; do not retry automatically");
        if (!ready) throw std::runtime_error("Calculation process exited: " + failure);
        if (reply.value("jsonrpc", std::string()) != "2.0" || reply.at("id") != id)
            throw std::runtime_error("Calculation response identity mismatch");
        if (reply.contains("error")) throw std::runtime_error(reply.at("error").dump());
        return reply.at("result");
    }

    void shutdown() noexcept
    {
        if (closed) return;
        try { call("close", json::object(), std::chrono::seconds(8)); } catch (...) {}
        closed = true;
        try { input.pipe().close(); } catch (...) {}
        std::error_code error;
        if (child) {
#ifdef _WIN32
            if (child->running(error) && !child->wait_for(std::chrono::seconds(3), error))
                child->terminate(error);
#else
            // Boost 1.84's timed wait on macOS forks a timer process whose
            // exit() runs the GUI's static destructors. Poll the worker directly.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (child->running(error) || error == std::errc::interrupted) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    child->terminate(error);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
#endif
            child->wait(error);
        }
        if (reader.joinable()) reader.join();
    }
    ~Impl() { shutdown(); }
};

RecommendationComputeClient::RecommendationComputeClient(const fs::path& worker, const fs::path& state,unsigned threads)
    : m_impl(new Impl(worker, state,threads)) {}
RecommendationComputeClient::~RecommendationComputeClient() = default;
json RecommendationComputeClient::start(const json& request, const json& plan, const json& context)
{ return m_impl->call("start", {{"request", request}, {"compute_plan", plan}, {"local_context", context}}, std::chrono::seconds(15)); }
json RecommendationComputeClient::get_status(const std::string& id)
{ return m_impl->call("get_status", {{"local_task_id", id}}, std::chrono::seconds(5)); }
json RecommendationComputeClient::capabilities()
{ return m_impl->call("capabilities", json::object(), std::chrono::seconds(5)); }
json RecommendationComputeClient::stop_and_recommend(const std::string& id, const std::string& event, const std::string& reason)
{ return m_impl->call("stop_and_recommend", {{"local_task_id", id}, {"stop_event_id", event}, {"reason", reason}}, std::chrono::seconds(12)); }
json RecommendationComputeClient::cancel(const std::string& id, const std::string& reason)
{ return m_impl->call("cancel", {{"local_task_id", id}, {"reason", reason}}, std::chrono::seconds(5)); }
void RecommendationComputeClient::close() { m_impl->shutdown(); }
}}}
