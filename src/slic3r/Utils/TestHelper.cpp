#include <atomic>
#include <chrono>
#include <thread>
#include <memory>
#include <stdexcept>

#include <miniz.h>
#include <boost/filesystem.hpp>
#include <fstream>
#include <boost/asio.hpp>

#include "TestHelper.hpp"
#include "UndoRedo.hpp"
#include "TestAsyncCallbacks.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Check3mfVendor.hpp"
#include "slic3r/GUI/Jobs/ArrangeJob.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/FilamentPanel.h"
#include "slic3r/GUI/MixedFilamentDialog.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/BBLTopbar.hpp"
#include "slic3r/GUI/Widgets/SideButton.hpp"
#include "slic3r/GUI/Widgets/WebView.hpp"
#include "slic3r/GUI/Widgets/ComboBox.hpp"
#include "slic3r/GUI/Widgets/PopupListStyle.hpp"
#include "slic3r/GUI/Widgets/CheckBox.hpp"
#include "slic3r/GUI/Widgets/ProgressDialog.hpp"
#include <wx/eventfilter.h>
#include "slic3r/GUI/print_manage/AppMgr.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "slic3r/GUI/WebGuideDialog.hpp"
#include "slic3r/GUI/OptionsGroup.hpp"
#include "slic3r/GUI/OG_CustomCtrl.hpp"
#include "slic3r/GUI/ParamsPanel.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoMmuSegmentation.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/PageFillSession.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityEntryImport.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/PainterProjectSave.hpp"
#include <wx/button.h>
#include <wx/timer.h>
#include <wx/weakref.h>
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityProjectCoordinator.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include <wx/glcanvas.h>
#include <wx/utils.h>
#include <wx/thread.h>
#include <wx/filedlg.h>
#include <wx/modalhook.h>
#include <imgui/imgui.h>
#include <cmath>
#include <map>
#include <set>
#include "libslic3r/Format/bbs_3mf.hpp"
using boost::asio::ip::tcp;
using namespace Slic3r;
using namespace Slic3r::GUI;

static const std::pair<unsigned int, unsigned int> THUMBNAIL_SIZE_3MF = {300, 300};

using ASync_Callback_Type = function<void(nlohmann::json)>;
static Test::AsyncCallbackRegistry<ASync_Callback_Type> async_callback_list;
static std::unordered_map<std::string, std::vector<std::pair<nlohmann::json, ASync_Callback_Type>>> event_async_callback_list;

#ifdef GPU_PAINT_PAGE_HOVER_TESTS
#include "slic3r/GUI/Notebook.hpp"
#include "tests/gpu_surface_paint/page_hover/Native.hpp"
#include "tests/gpu_surface_paint/page_hover/ProductionDrawProbe.hpp"
#include "tests/gpu_surface_paint/page_hover/HistoryRecovery.hpp"
#endif

namespace Test {

bool enable_test;
static std::atomic<bool> application_ready{false};

void mark_app_ready()
{
    // Called on the GUI thread only after startup has completed successfully.
    if (wxGetApp().initialized() && wxGetApp().preset_bundle && wxGetApp().plater())
        application_ready.store(true);
}
/////////////////////////////////////BASE////////////////////////////////////////

// static inline void test_helper_app_respone(std::string cmd, nlohmann::json ret)
//{
//     ADD_TEST_RESPONE("TestHelper", cmd, 0, ret.dump(-1, ' ', true));
// }

class ClientSession
{
public:
    ClientSession(tcp::socket socket) : socket_(std::move(socket)) {}

    void start() { do_read(); }

    void do_write(std::string datas)
    {
        auto p = std::make_shared<std::string>(std::move(datas)); // Keep buffer alive for async write
        boost::asio::async_write(socket_, boost::asio::buffer(*p), [this, p](boost::system::error_code /*ec*/, std::size_t /*length*/) {});

        // boost::asio::async_write(socket_, boost::asio::buffer(datas.c_str(), datas.size()),
        //                          [this](boost::system::error_code ec, std::size_t /*length*/) {
        //     });
    }

    std::function<void(std::string&)> read_callback = [](std::string&) {};

private:
    void do_read()
    {
        socket_.async_read_some(boost::asio::buffer(&readbuff, 2048), [this](boost::system::error_code ec, std::size_t length) {
            if (!ec) {
                std::string output(readbuff, length);
                read_callback(output);
            } else {
                if (ec == boost::asio::error::eof || ec == boost::asio::error::connection_reset) {
                    socket_.close();
                    return;
                }
            }
            do_read();
        });
    }

    tcp::socket socket_;
    int         buff_len;
    char        readbuff[2048];
};

class TCPServer
{
public:
    TCPServer(boost::asio::io_context& io_context, short port) : acceptor_(io_context)
    {
        boost::system::error_code ec;
        acceptor_.set_option(tcp::acceptor::reuse_address(true), ec);

        tcp::endpoint endpoint(tcp::v4(), port);
        acceptor_.open(endpoint.protocol());
        acceptor_.bind(endpoint);
        acceptor_.listen();
        do_accept();
    }

    std::function<void(ClientSession*)> accept_callback = [](ClientSession*) {};
    std::unique_ptr<ClientSession>      client_;

private:
    void do_accept()
    {
        acceptor_.async_accept([this](boost::system::error_code ec, tcp::socket socket) {
            if (!ec) {
                client_.reset();
                client_ = std::make_unique<ClientSession>(std::move(socket));
                accept_callback(client_.get());
            }
            do_accept();
        });
    }

    tcp::acceptor acceptor_;
};

class CmdChannel
{
public:
    CmdChannel(short port)
    {
        server                  = new TCPServer(io_context, port);
        server->accept_callback = [this](ClientSession* session) {
            session->read_callback = std::bind(&CmdChannel::parse_string_to_cmd, this, std::placeholders::_1);
            session->start();
        };
    }

    void start()
    {
        try {
            thd = std::thread([this]() { io_context.run(); });
        } catch (std::exception& e) {}
    }
    void stop()
    {
        io_context.stop();
        if (thd.joinable())
            thd.join();
    }
    void cmd_respone(std::string respone) 
    { 
        if (!server->client_) {
            BOOST_LOG_TRIVIAL(warning) << "No client connected to test socket";
            return;
        }
        server->client_->do_write(respone); 
    }

private:
    void parse_string_to_cmd(std::string& info)
    {
        auto cmd_index = info.find(";");
        auto cmd       = info.substr(0, cmd_index);
        auto arg       = info.substr(cmd_index + 1, info.length() - cmd_index);
        Visitor().call_cmd(cmd, arg);
    }

    boost::asio::io_context io_context;
    TCPServer*              server;
    std::thread             thd;
};

TestHelper::TestHelper(bool enable)
{
    if (enable) {
        register_cmd();
        call_cmd = std::bind(&TestHelper::call_cmd_inner, this, std::placeholders::_1, std::placeholders::_2);
        init_cmd_channel(12345); // open cmd socket
    }
}

TestHelper::~TestHelper()
{
    if (m_cmd_channel) {
        m_cmd_channel->stop();
    }
}

void TestHelper::cmd_respone(std::string cmd, nlohmann::json ret) { m_cmd_channel->cmd_respone(cmd + ";" + ret.dump(-1, ' ', true)); }

void TestHelper::init_cmd_channel(short port)
{
    m_cmd_channel = new CmdChannel(port);
    m_cmd_channel->start();
}

std::string TestHelper::call_cmd_inner(std::string cmd, std::string json_str)
{
    constexpr int  FAILED = 1;
    constexpr int  OK     = 0;
    nlohmann::json ret;
    auto           gen_failed_json = [&ret, FAILED](std::string err) -> nlohmann::json& {
        ret["code"]    = FAILED;
        ret["error"]   = err;
        ret["payload"] = "";
        return ret;
    };
    auto gen_ok_json = [&ret, OK](std::string payload) -> nlohmann::json& {
        ret["code"]  = OK;
        ret["error"] = "OK";
        // ret["payload"] = payload;
        try {
            ret["payload"] = nlohmann::json::parse(payload); // Try to parse JSON payload
        } catch (...) {
            ret["payload"] = payload; // Fallback: store raw string payload
        }
        return ret;
    };
    // cp internal cmd
    auto inner_it = m_inner_cmd2func.find(cmd);
    if (inner_it != m_inner_cmd2func.end())
    {
        nlohmann::json arg;
        try
        {
            if (!json_str.empty())
                arg = json::parse(json_str);
            std::string err;
            std::string payload;
            inner_it->second(arg, payload, err);
            return payload;
        } catch (const std::exception& e) {
            return "";
        }
    }
    // Internal dispatch and replies must remain available during startup.
    if (!application_ready.load() && cmd != "ping" && cmd != "query_status" &&
        cmd != "app_ready" && cmd != "handle_app_cmd" && cmd != "cmd_respone") {
        cmd_respone(cmd, gen_failed_json("app not ready"));
        return "_";
    }
    // socket exposed cmd
    auto it = m_cmd2func.find(cmd);
    if (it == m_cmd2func.end()) {
        cmd_respone(cmd, gen_failed_json("COMMAND NOT FAOUND"));
        return "_";
    }
    try {
        nlohmann::json arg;
        arg = json::parse(json_str);
        std::string err;                                 // Error message
        std::string payload;                             // Serialized payload
        int         res = it->second(arg, payload, err); // Registered handler should serialize payload (dump)
        if (res == 0)
            cmd_respone(cmd, gen_ok_json(payload));
        else if (res > 0)
            cmd_respone(cmd, gen_failed_json(err));
        else if (res < 0)
            void(); // is async;
    } catch (const nlohmann::json::parse_error& err) {
        cmd_respone(cmd, gen_failed_json("PARSE arg FAILED"));
    } catch (const std::exception& e) {
        cmd_respone(cmd, gen_failed_json(std::string("EXEC CMD ERROR, ") + e.what()));
    }
    return "_";
}

void call_when_target_eventloop_exec(std::string cmd, nlohmann::json& arg, ASync_Callback_Type callback)
{
    wxCommandEvent e(EVT_TEST_HELPER_CMD);
    const std::string key = async_callback_list.add(cmd, std::move(callback));
    try {
        arg["cmd"] = key;
        e.SetString(arg.dump(-1, ' ', true));
        wxPostEvent(&wxGetApp(), e);
    } catch (...) {
        async_callback_list.take(key); // Posting failed; retire this callback only.
        throw;
    }
}

void respone_on_next_eventloop(std::string command, int code, std::string error = "", nlohmann::json ret = {})
{
    call_when_target_eventloop_exec(
        command, 
        ret,
        [code, error](nlohmann::json ret) 
        {
            ret["ret"] = code;
            if (!error.empty())
                ret["error"] = error;
            Test::Visitor().call_cmd("cmd_respone", ret.dump(-1, ' ', true));
        }
    );
}

void call_when_event_spread(std::string event, nlohmann::json& arg, ASync_Callback_Type callback)
{
    if (event_async_callback_list.find(event) == event_async_callback_list.end())
        event_async_callback_list[event] = {};
    event_async_callback_list[event].emplace_back(std::pair{arg, callback});
}

static void remove_event_spread_callbacks_for_cmd(const std::string& event, const std::string& cmd)
{
    auto event_it = event_async_callback_list.find(event);
    if (event_it == event_async_callback_list.end())
        return;

    auto& callbacks = event_it->second;
    for (auto callback_it = callbacks.begin(); callback_it != callbacks.end();) {
        const auto& callback_arg = callback_it->first;
        if (callback_arg.is_object() && callback_arg.value("cmd", std::string()) == cmd)
            callback_it = callbacks.erase(callback_it);
        else
            ++callback_it;
    }
    if (callbacks.empty())
        event_async_callback_list.erase(event_it);
}

static int event_spread(nlohmann::json arg, std::string& payload, std::string& error)
{
    auto event = arg["event"].get<std::string>();
    auto param = arg["param"].get<std::string>();

    auto it = event_async_callback_list.find(event);
    if (it != event_async_callback_list.end())
    {
        //
        //    support event:
        //    "canvas_render_finished"
        //    "slice_compete"
        //    "slice_started"
        //    "slice_all_completed"
        //    "sendToPrint_loaded"
        //    "test_exec_js_respone"
        //
        for (auto& pair : it->second)
        {
            auto para = pair.first;
            para["param"] = param;
            pair.second(para);
        }

        event_async_callback_list.erase(event);
    }
    return 0;
}


class Status
{
public:
    enum AsyncCmdStatus{
        Unfinished = 0,
        Finished = 1,
        None = 2
    };
    enum StatusType {
        AppReady = 0,
        AsyncCmd = 1
    };
    std::string                        app_id;
    std::map<std::string, AsyncCmdStatus> cmd_status;
    bool                                  capture_mode = false;
    std::atomic<bool>                     ban_dialog{true};

    Status()
    {
        auto now = std::chrono::system_clock::now();
        auto duration = now.time_since_epoch();
        auto millis   = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
        app_id        = std::to_string(millis);
    }

    AsyncCmdStatus query_cmd_status(std::string cmd)
    { 
        if (cmd_status.find(cmd) == cmd_status.end())
            return None;
        auto cmd_state = cmd_status[cmd];
        if (cmd_state == Finished) // Burn after Finished and Reading
            cmd_status.erase(cmd);
        return cmd_state;
    }
    void set_cmd_status(std::string cmd, AsyncCmdStatus state) { 
        cmd_status[cmd] = state;
    }
} status;

/////////////////////////////////////CMD////////////////////////////////////////

static int app_ready(nlohmann::json arg, std::string& payload, std::string& error)
{
    // Keep the command callable, but clients must not set readiness.
    if (!application_ready.load()) {
        error = "app not ready";
        return 3;
    }
    payload = status.app_id;
    return 0;
}

// Exercise the same JSON importer as the file dialog, without touching the
// active bundle, its user directory or the application's archive staging area.
static int probe_filament_import(nlohmann::json arg, std::string& payload, std::string& error)
{
    namespace fs = boost::filesystem;
    try {
        if (!enable_test || !application_ready.load())
            throw std::runtime_error("Expected a ready test session");
        const auto& input = arg.at("preset");
        const auto name = input.at("name").get<std::string>();
        if (!input.is_object() || input.dump().size() > 65536 ||
            name.empty() || name.size() > 100 || name.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 @._-") != std::string::npos ||
            !input.contains("filament_settings_id") || input.contains("printer_settings_id") ||
            input.contains("print_settings_id") || !input.at("inherits").is_string())
            throw std::runtime_error("Expected a standalone filament preset");

        struct Scratch {
            fs::path path = fs::temp_directory_path() / fs::unique_path("filament-%%%%-%%%%-%%%%");
            Scratch() { if (!fs::create_directory(path)) throw std::runtime_error("Cannot create import directory"); }
            ~Scratch() { boost::system::error_code ec; fs::remove_all(path, ec); }
        } scratch;
        const auto source = scratch.path / "input.json";
        std::ofstream stream;
        stream.exceptions(std::ios::failbit | std::ios::badbit);
        stream.open(source.string(), std::ios::binary);
        stream << input.dump();
        stream.close();

        PresetBundle bundle;
        bundle.set_is_validation_mode(true);
        bundle.load_vendor_configs_from_json(resources_dir() + "/profiles", "Creality", PresetBundle::LoadSystem,
                                             ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
        bundle.filaments.update_user_presets_directory(scratch.path.string(), "filament");
        PresetsConfigSubstitutions substitutions;
        std::vector<std::string> files;
        int overwrite = 0;
        std::string file = source.string();
        if (!bundle.import_json_presets(substitutions, file, [](const std::string&) { return 2; },
                                        ForwardCompatibilitySubstitutionRule::Enable, overwrite, files) || files.empty())
            throw std::runtime_error("Filament import failed");

        auto rows = nlohmann::json::array();
        for (const auto& preset : bundle.filaments.get_presets()) {
            if (!preset.is_user())
                continue;
            const auto& cfg = preset.config;
            const auto* printers = cfg.option<ConfigOptionStrings>("compatible_printers");
            const auto* speed = cfg.option<ConfigOptionFloats>("filament_max_volumetric_speed");
            const auto* advance = cfg.option<ConfigOptionFloats>("pressure_advance");
            if (!printers || !speed || !advance || !fs::is_regular_file(preset.file))
                throw std::runtime_error("Incomplete imported filament");
            std::vector<std::string> compatible;
            for (const auto& machine : printers->values) {
                const auto* printer = bundle.printers.find_preset_baseline(machine);
                if (printer && is_compatible_with_printer(bundle.filaments.get_preset_with_vendor_profile(preset),
                                                         bundle.printers.get_preset_with_vendor_profile(*printer)))
                    compatible.push_back(machine);
            }
            rows.push_back({{"name", preset.name}, {"parent", cfg.opt_string("inherits")},
                            {"compatible", compatible}, {"speed", speed->values}, {"advance", advance->values}});
        }
        payload = nlohmann::json{{"presets", rows}}.dump();
        return 0;
    } catch (const std::exception& e) {
        error = e.what();
        return 1;
    }
}

static int inspect_filament_sync_labels(nlohmann::json arg, std::string& payload, std::string&)
{
    DM::Device device{};
    device.model = arg.at("model").get<std::string>();
    device.cfsName = arg.at("source").get<std::string>();
    const auto labels = arg.contains("slot")
        ? FilamentSyncLabels::selected(device, wxString::FromUTF8(arg.at("slot").get<std::string>().c_str()))
        : FilamentSyncLabels::automatic(device, arg.at("box_id").get<int>(), arg.at("material_id").get<int>(),
                                        arg.value("cfs_mini", false));
    payload = nlohmann::json{{"display", labels.display.ToStdString()}, {"mapping", labels.mapping.ToStdString()}}.dump();
    return 0;
}

static int query_status(nlohmann::json arg, std::string& payload, std::string& error) 
{
    int status_type = arg["type"].get<int>();
    if (status_type == Status::AppReady)
    {
        if (!application_ready.load())
        {
            error = "app not ready";
            return 3;
        }
        payload = status.app_id; 
        return 0;
    }
    else if (status_type == Status::AsyncCmd)
    {
        auto cmd = arg["cmd"].get<std::string>();
        nlohmann::json ret;
        ret["cmd"]    = cmd;
        ret["status"] = (int) status.query_cmd_status(cmd);
        payload = ret.dump(-1, ' ', true);
        return 0;
    }    
    error = "unsupport status type";
    return 1;
}

static int capture(nlohmann::json arg, std::string& payload, std::string& error)
{
    nlohmann::json output;
    auto           plater = wxGetApp().plater();
    if (!plater) {
        error = "plater object is nullptr";
        return 1;
    }

    auto callback = [](nlohmann::json arg) {
        std::string    save_as_fmt, type;
        int            capture_w, capture_h;
        nlohmann::json output;
        try {
            save_as_fmt = arg["save_as"].get<std::string>();
            type        = arg["type"].get<std::string>();
            capture_w   = arg["w"].get<int>();
            capture_h   = arg["h"].get<int>();
        } catch (nlohmann::json::parse_error& e) {
            nlohmann::json output;
            output["ret"] = 1;
            Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
            return;
        }

        auto                                    plater     = wxGetApp().plater();
        decltype(plater->get_view3D_canvas3D()) canvas_ins = nullptr;
        if (arg["type"].get<std::string>() == "preview")
            canvas_ins = plater->get_preview_canvas3D();
        else if (arg["type"].get<std::string>() == "ready")
            canvas_ins = plater->get_view3D_canvas3D();
        else {
            output["ret"]   = 1;
            output["error"] = "not support capture type";
            Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
            return;
        }
        auto plater_size = plater->get_partplate_list().get_plate_count();
        for (auto i = 0; i < plater_size; ++i) {
            int                    THUMBNAIL_SIZE_3MF[] = {capture_w, capture_h};
            ThumbnailData          data;
            const ThumbnailsParams thumbnail_params = {{}, false, true, true, true, i};
            canvas_ins->render_thumbnail(data, THUMBNAIL_SIZE_3MF[0], THUMBNAIL_SIZE_3MF[1], thumbnail_params, Camera::EType::Ortho);

            size_t png_size = 0;
            void*  png_data = tdefl_write_image_to_png_file_in_memory_ex((const void*) data.pixels.data(), data.width, data.height, 4,
                                                                         &png_size, MZ_DEFAULT_COMPRESSION, 1);
            // save as png
            std::string save_as = save_as_fmt;
            auto        rep_inx = save_as.find("%s");
            save_as.replace(rep_inx, 2, std::to_string(i + 1));
            std::ofstream ofs(save_as, std::ofstream::binary);
            ofs.write((char*) png_data, png_size);
            ofs.close();
        }

        output["ret"] = 0;
        Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
    };

    call_when_target_eventloop_exec("capture", arg, callback);
    return -1;
}

static int capture_plate_overview_cmd(nlohmann::json arg, std::string& payload, std::string& error)
{
    call_when_target_eventloop_exec("capture_plate_overview", arg, [](nlohmann::json j) {
        nlohmann::json output;
        try {
            const std::string save_as = j.at("save_as").get<std::string>();
            const std::string view    = j.value("view", "top");

            auto plater = wxGetApp().plater();
            if (plater == nullptr) {
                throw std::runtime_error("plater object is nullptr");
            }

            auto canvas = plater->get_view3D_canvas3D();
            if (canvas == nullptr) {
                throw std::runtime_error("3D canvas object is nullptr");
            }

            canvas->select_view(view);
            canvas->zoom_to_plate(REQUIRES_ZOOM_TO_ALL_PLATE);

            wxImage image;
            canvas->render_on_image(image);
            if (!image.IsOk()) {
                throw std::runtime_error("failed to capture 3D canvas");
            }
            if (!image.SaveFile(wxString::FromUTF8(save_as), wxBITMAP_TYPE_PNG)) {
                throw std::runtime_error("failed to save captured image: " + save_as);
            }

            output["ret"]     = 0;
            output["save_as"] = save_as;
            output["width"]   = image.GetWidth();
            output["height"]  = image.GetHeight();
        } catch (const std::exception& e) {
            output["ret"]   = 1;
            output["error"] = e.what();
        }

        Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
    });

    return -1;
}

// This function handles EVT_TEST_HELPER_CMD events
static int handle_app_cmd(nlohmann::json arg, std::string& payload, std::string& error)
{
    std::string cmd = arg["cmd"].get<std::string>();
    auto callback = async_callback_list.take(cmd);
    if (!callback) {
        error = "unknown app callback";
        return 1;
    }
    // Check again on the GUI thread before touching application objects.
    if (!application_ready.load() || !wxGetApp().initialized() ||
        !wxGetApp().preset_bundle || !wxGetApp().plater()) {
        nlohmann::json out = {{"ret", 1}, {"error", "app not ready"}};
        Test::Visitor().call_cmd("cmd_respone", out.dump());
        return -1;
    }
    callback(arg); // No registry lock is held while GUI/application code runs.
    return -1;
}

static int cmd_respone_wrapper(nlohmann::json arg, std::string& payload, std::string& error)
{
    int ret = 0;
    if (arg.contains("ret")) {
        ret = arg["ret"].get<int>();
        arg.erase("ret");
    }
    if (arg.contains("error")) {
        error = arg["error"].get<std::string>();
        arg.erase("error");
    }

    payload = arg.dump(-1, ' ', true);
    return ret;
}

static int empty_respone(nlohmann::json arg, std::string& payload, std::string& error) { return 0; }

static int trigger_load_project(nlohmann::json arg, std::string& payload, std::string& error)
{
    status.set_cmd_status("trigger_load_project", Status::Unfinished);
    call_when_target_eventloop_exec(
        "trigger_load_project", 
        arg, 
        [](nlohmann::json arg) {
            wxGetApp().plater()->load_project(wxString::FromUTF8(arg["file"].get<std::string>()));
            status.set_cmd_status("trigger_load_project", Status::Finished);
        });
    return 0; 
}

// Read the live controls without reloading the page: a reload would hide stale selections.
static nlohmann::json filament_role_state()
{
    auto* tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
    if (!tab || !tab->get_config() || !wxGetApp().preset_bundle)
        throw std::runtime_error("Print settings are not available");
    nlohmann::json state;
    state["physical_count"] = wxGetApp().preset_bundle->filament_presets.size();
    state["plate_count"] = wxGetApp().plater()->get_partplate_list().get_plate_count();
    for (const char* key : {"sparse_infill_filament", "solid_infill_filament", "wall_filament", "wipe_tower_filament"}) {
        auto* choice = dynamic_cast<GUI::Choice*>(tab->get_field(key));
        auto* combo = choice ? dynamic_cast<::ComboBox*>(choice->window) : nullptr;
        if (!combo)
            throw std::runtime_error(std::string("Missing filament selector: ") + key);
        state[key] = {{"value", tab->get_config()->opt_int(key)}, {"selection", combo->GetSelection()},
                      {"count", combo->GetCount()}};
    }
    return state;
}

static bool load_test_project(Plater &plater, const wxString &file, const nlohmann::json &args)
{
    // Simulate only the native mismatch dialog choice. The actual preset
    // switch still goes through the same post-load path as an interactive import.
    ScopeGuard clear_choice([] { ChoosePresetDlg::test_project_printer.clear(); });
    ChoosePresetDlg::test_project_printer = args.value("project_printer", std::string());
    if (!args.contains("remembered_bed"))
        return plater.load_project(file);

    const auto printer = wxGetApp().preset_bundle->printers.get_selected_preset_name();
    auto *app = wxGetApp().app_config;
    const auto previous = app->get_printer_setting(printer, "curr_bed_type");
    ScopeGuard restore([app, printer, previous] {
        confirm_import_printer = false;
        app->set_printer_setting(printer, "curr_bed_type", previous);
    });
    app->set_printer_setting(printer, "curr_bed_type", args.at("remembered_bed").get<std::string>());
    confirm_import_printer = true;
    return plater.load_project(file);
}

static int trigger_load_project2(nlohmann::json arg, std::string& payload, std::string& error)
{
    const auto started_at = std::chrono::steady_clock::now();
    call_when_target_eventloop_exec("trigger_load_project2", arg, [started_at](nlohmann::json j) {
        static const std::string render_event = "canvas_render_finished";
        nlohmann::json out;
        bool                 render_callback_registered = false;
        std::string          render_callback_cmd;
        auto                 response_sent = std::make_shared<bool>(false);
        try {
            auto file                   = j.at("file").get<std::string>();
            bool discard_preset_changes = j.value("discard_preset_changes", false);
            render_callback_cmd          = j.at("cmd").get<std::string>();
            auto* plater                 = wxGetApp().plater();
            if (plater == nullptr)
                throw std::runtime_error("plater is not available");

            if (discard_preset_changes) {
                wxGetApp().discard_all_current_preset_changes(); // Reset presets
            }

            const bool inspect_roles = j.value("inspect_filament_roles", false);
            if (inspect_roles) {
                auto* tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
                if (!tab)
                    throw std::runtime_error("Print tab is not available");
                tab->select_item(wxString("Multimaterial"));
            }
            const bool inspect_bed = j.contains("remembered_bed");
            const bool loaded = load_test_project(*plater, wxString::FromUTF8(file), j);
            if (!loaded)
                throw std::runtime_error("Project did not load");
            nlohmann::json bed;
            if (inspect_bed) {
                auto &bundle = *wxGetApp().preset_bundle;
                bed["printer"] = bundle.printers.get_selected_preset_name();
                bed["project"] = static_cast<int>(bundle.project_config.opt_enum<BedType>("curr_bed_type"));
                bed["sidebar"] = static_cast<int>(plater->sidebar_printer().get_selected_bed_type());
            }
            const auto roles = inspect_roles ? filament_role_state() : nlohmann::json();

            if (!plater->is_view3D_shown())
                throw std::runtime_error("View3D is not the current canvas after loading project");
            auto* canvas = plater->get_view3D_canvas3D();
            if (canvas == nullptr || canvas->get_canvas_type() != GLCanvas3D::ECanvasType::CanvasView3D)
                throw std::runtime_error("View3D canvas is not available");
            if (!canvas->is_rendering_enabled())
                throw std::runtime_error("View3D rendering is disabled");

            call_when_event_spread(render_event, j, [started_at, file, response_sent, roles, bed](nlohmann::json) {
                if (*response_sent)
                    return;
                *response_sent = true;
                const auto duration_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - started_at).count();

                nlohmann::json response;
                response["ret"]         = 0;
                response["error"]       = "OK";
                response["file"]        = file;
                response["status"]      = "loaded";
                response["duration_ms"] = duration_ms;
                if (!bed.is_null())
                    response["bed"] = bed;
                if (!roles.is_null())
                    response["filament_roles"] = roles;
                Test::Visitor().call_cmd("cmd_respone", response.dump(-1, ' ', true));
            });
            render_callback_registered = true;

            canvas->set_as_dirty();
            canvas->render();
            if (!*response_sent) {
                *response_sent = true;
                remove_event_spread_callbacks_for_cmd(render_event, render_callback_cmd);
                render_callback_registered = false;
                throw std::runtime_error("View3D render did not reach canvas_render_finished");
            }

            return; // The render callback already sent the successful response.
        } catch (const std::exception& e) {
            if (render_callback_registered) {
                *response_sent = true;
                remove_event_spread_callbacks_for_cmd(render_event, render_callback_cmd);
            }
            out["ret"]   = 1;
            out["error"] = std::string("load_project exception: ") + e.what();
        } catch (...) {
            if (render_callback_registered) {
                *response_sent = true;
                remove_event_spread_callbacks_for_cmd(render_event, render_callback_cmd);
            }
            out["ret"]   = 1;
            out["error"] = "load_project unknown error";
        }
        Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
    });
    return -1; // Async: prevent call_cmd_inner from sending automatic OK
}

static wxWindow* FindButton(wxWindow* root, int id, const wxString& name, const wxString& label)
{
    if (!root)
        return nullptr;

    // 1) Find by id
    if (id != wxID_ANY) {
        if (auto* w = wxWindow::FindWindowById(id, root))
            return w;
    }
    // 2) Then by name
    if (!name.empty()) {
        if (auto* w = wxWindow::FindWindowByName(name, root))
            return w;
    }
    // 3) Finally recurse by label
    if (!label.empty()) {
        if (auto* btn = wxDynamicCast(root, wxButton)) {
            if (btn->GetLabel() == label)
                return btn;
        }
        for (auto* child : root->GetChildren()) {
            if (auto* found = FindButton(child, wxID_ANY, "", label))
                return found;
        }
    }
    return nullptr;
}

static void PostButtonClick(wxWindow* btn)
{
    // Post a button click event to the target control
    wxCommandEvent evt(wxEVT_BUTTON, btn->GetId());
    evt.SetEventObject(btn);
    wxPostEvent(btn, evt);
}

static void reply_button_click(wxWindow* button, const char* failure = nullptr)
{
    nlohmann::json out;
    if (failure) {
        out = {{"ret", 1}, {"error", failure}};
    } else {
        try {
            const auto* native = wxDynamicCast(button, wxButton);
            out = {{"ret", 0}, {"info", "wxEVT_BUTTON posted"}, {"id", button->GetId()},
                   {"name", std::string(button->GetName().ToUTF8())},
                   {"label", native ? std::string(native->GetLabel().ToUTF8()) : ""}};
            PostButtonClick(button);
        } catch (const std::exception& ex) {
            out = {{"ret", 1}, {"error", std::string("exception: ") + ex.what()}};
        }
    }
    Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
}

static bool button_ready(wxWindow* button)
{
    return button && !button->IsBeingDeleted() && button->IsEnabled() && button->IsShown();
}

// Keep polling on the GUI thread. A timer owned by the frame would deliver
// wxEVT_TIMER to the frame instead of the callback that retires this request.
class ButtonClickPoll final : public wxTimer
{
    using Clock = std::chrono::steady_clock;
    wxWeakRef<wxWindow> m_top;
    int m_id;
    wxString m_name, m_label;
    int m_interval;
    Clock::time_point m_deadline;

    void finish(wxWindow* button, const char* failure = nullptr)
    {
        Stop();
        if (auto* top = m_top.get())
            top->Unbind(wxEVT_DESTROY, &ButtonClickPoll::on_destroy, this);
        wxTheApp->ScheduleForDestruction(this);
        reply_button_click(button, failure);
    }

    void on_destroy(wxWindowDestroyEvent& event)
    {
        event.Skip();
        if (event.GetEventObject() == m_top.get())
            finish(nullptr, "top window destroyed");
    }

public:
    ButtonClickPoll(wxWindow* top, int id, const wxString& name, const wxString& label, int timeout, int interval)
        : m_top(top), m_id(id), m_name(name), m_label(label), m_interval(interval),
          m_deadline(Clock::now() + std::chrono::milliseconds(timeout))
    {
        top->Bind(wxEVT_DESTROY, &ButtonClickPoll::on_destroy, this);
    }

    void Notify() override
    {
        auto* top = m_top.get();
        if (!top || top->IsBeingDeleted() || top != wxTheApp->GetTopWindow())
            return finish(nullptr, "top window destroyed or replaced");

        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(m_deadline - Clock::now());
        if (remaining.count() <= 0)
            return finish(nullptr, "timeout waiting for button to become enabled/visible");

        auto* button = FindButton(top, m_id, m_name, m_label);
        if (button_ready(button))
            return finish(button);
        if (!StartOnce((std::min)(m_interval, static_cast<int>(remaining.count()))))
            finish(nullptr, "failed to start button timer");
    }
};

static int click_button_cmd(nlohmann::json arg, std::string& payload, std::string& error)
{
    const int timeout = arg.value("timeout_ms", 5000);
    const int interval = arg.value("interval_ms", 100);
    if (timeout < 0 || interval <= 0) {
        error = "timeout_ms must be non-negative and interval_ms must be positive";
        return 1;
    }
    const int id = arg.value("id", static_cast<int>(wxID_ANY));
    const auto name = arg.value("name", std::string());
    const auto label = arg.value("label", std::string());
    call_when_target_eventloop_exec("click_button", arg, [=](nlohmann::json) {
        wxWindow* top = wxTheApp->GetTopWindow();
        if (!top || top->IsBeingDeleted())
            return reply_button_click(nullptr, "no top window");

        const wxString wx_name = wxString::FromUTF8(name);
        const wxString wx_label = wxString::FromUTF8(label);
        auto* button = FindButton(top, id, wx_name, wx_label);
        if (!button)
            return reply_button_click(nullptr, "button not found (id/name/label unmatched)");
        if (button_ready(button))
            return reply_button_click(button);

        auto* poll = new ButtonClickPoll(top, id, wx_name, wx_label, timeout, interval);
        poll->Notify();
    });
    return -1;
}

static int export_gcode_cmd(nlohmann::json arg, std::string& payload, std::string& error)
{
    const auto started_at = std::chrono::steady_clock::now();
    // Run in GUI thread
    call_when_target_eventloop_exec("export_gcode_3mf", arg, [started_at](nlohmann::json j) {
        nlohmann::json out;

        try {
            auto plater = wxGetApp().plater();
            if (!plater) {
                out["ret"]   = 1;
                out["error"] = "plater is null";
                Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
                return;
            }

            // Parse parameters
            bool     export_all = false;
            fs::path output;
            try {
                if (j.contains("export_all"))
                    export_all = j["export_all"].get<bool>();
                if (j.contains("output"))
                    output = j["output"].get<std::string>();
                else {
                    out["ret"]   = 1;
                    out["error"] = "missing 'output'";
                    Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
                    return;
                }
            } catch (const std::exception& e) {
                out["ret"]   = 1;
                out["error"] = std::string("bad args: ") + e.what();
                Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
                return;
            }

            // Call headless export without touching UI
            std::string err;
            int         ret = plater->export_gcode_3mf_headless(output, export_all, err);

            if (ret == 0) {
                out["ret"] = 0;
                out["duration_ms"] = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - started_at).count();
                out["export_all"] = export_all;
                out["output"]     = output.string();
            } else {
                out["ret"]        = ret;
                out["error"]      = err;
                out["export_all"] = export_all;
                out["output"]     = output.string();
            }
        } catch (const std::exception& e) {
            out["ret"]   = 1;
            out["error"] = e.what();
        }

        // Response will be converted to code/error/payload by cmd_respone_wrapper
        Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
    });

    return -1; // Async
}
static int get_error_cmd(nlohmann::json arg, std::string& payload, std::string& error)
{
    call_when_target_eventloop_exec("get_error", arg, [](nlohmann::json j) {
        nlohmann::json out;
        try {
            out["ret"]   = 0;
            auto notification_manager = wxGetApp().plater()->get_notification_manager();
            out["data"] = notification_manager->get_all_notification();
        
        } catch (const std::exception& e) {
            out["ret"]   = 1;
            out["error"] = e.what();
        }
        BOOST_LOG_TRIVIAL(warning) << out.dump(-1, ' ', true);
        Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true)); 
        });
    return -1;
}

static int inspect_filament_guide(nlohmann::json arg, std::string&, std::string&)
{
    call_when_target_eventloop_exec("inspect_filament_guide", arg, [](nlohmann::json j) {
        nlohmann::json out;
        try {
            auto &app = wxGetApp();
            if (!enable_test || !app.preset_bundle || !app.has_current_preset_changes())
                throw std::runtime_error("Expected a project with unsaved preset edits in test mode");

            // Apply the real guide decision to a copy so the test cannot save a new user selection.
            const auto &original = *app.preset_bundle;
            auto bundle = std::make_unique<PresetBundle>(original);
            const auto name = j.at("name").get<std::string>();
            auto *target = bundle->filaments.find_preset(name);
            if (!target || !target->is_system || !target->is_compatible)
                throw std::runtime_error("Expected a compatible system filament");

            std::map<std::string, std::string> enabled;
            for (const auto &slot : bundle->filament_presets)
                enabled[slot] = "true";
            if (enabled.count(name))
                throw std::runtime_error("Test filament is already in use");
            AppConfig current, selection;
            current.set_section(AppConfig::SECTION_FILAMENTS, enabled);
            target->set_visible_from_appconfig(current);
            out["initial"] = target->is_visible;
            struct DialogCapture final : wxModalDialogHook {
                std::vector<std::string> titles;
                int Enter(wxDialog *dialog) override {
                    titles.push_back(into_u8(dialog->GetTitle()));
                    return wxID_CANCEL;
                }
            } dialogs;
            dialogs.Register();
            bool transfer = false;
            for (bool add : {true, false}) {
                if (add)
                    enabled[name] = "true";
                else
                    enabled.erase(name);
                selection.set_section(AppConfig::SECTION_FILAMENTS, enabled);
                const bool ok = GuideFrame::apply_config(GuideFrame::BBL_FILAMENT_ONLY, selection, &current,
                                                         bundle.get(), app.preset_updater, transfer);
                const auto *after = bundle->filaments.find_preset(name);
                out["steps"].push_back({
                    {"applied", ok}, {"visible", after && after->is_visible},
                    {"enabled", current.get_section(AppConfig::SECTION_FILAMENTS).count(name) != 0},
                    {"slots", bundle->filament_presets == original.filament_presets},
                    {"project", bundle->project_config.equals(original.project_config)},
                    {"printer", bundle->printers.get_edited_preset().config.equals(original.printers.get_edited_preset().config)},
                    {"filament", bundle->filaments.get_edited_preset().config.equals(original.filaments.get_edited_preset().config)},
                    {"process", bundle->prints.get_edited_preset().config.equals(original.prints.get_edited_preset().config)}
                });
                if (!ok)
                    break;
            }
            out["dialogs"] = dialogs.titles;
            out["transfer"] = transfer;
            out["ret"] = 0;
        } catch (const std::exception &e) {
            out["ret"] = 1;
            out["error"] = e.what();
        }
        Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
    });
    return -1;
}

// The paint test driver requires Prepare. Color edits also need coverage in Preview.
static int preview_filament(nlohmann::json arg, std::string&, std::string&)
{
    call_when_target_eventloop_exec("preview_filament", arg, [](nlohmann::json j) {
        nlohmann::json out;
        try {
            auto* plater = wxGetApp().plater();
            auto* plate = plater ? plater->get_partplate_list().get_curr_plate() : nullptr;
            if (!enable_test || !plate || !wxGetApp().preset_bundle)
                throw std::runtime_error("Expected an active plate in test mode");
            const auto slot = j.at("slot").get<size_t>();
            if (j.contains("color")) {
                const auto color = j.at("color").get<std::string>();
                if (color.size() != 7 || color.front() != '#' ||
                    color.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos)
                    throw std::runtime_error("Expected #RRGGBB");
                auto* panel = dynamic_cast<::FilamentPanel*>(plater->sidebar().filament_panel());
                if (!panel || !plater->is_preview_shown())
                    throw std::runtime_error("Expected the filament panel in Preview");
                const auto items = panel->get_filament_items();
                if (slot >= items.size() || !items[slot] || items[slot]->index() != int(slot))
                    throw std::runtime_error("Invalid physical filament slot");
                items[slot]->update_bk_color(color);
            }
            const auto& config = wxGetApp().preset_bundle->project_config;
            const auto* colors = config.option<ConfigOptionStrings>("filament_colour");
            if (!colors || slot >= colors->values.size())
                throw std::runtime_error("Missing filament color");
            out["color"] = colors->values[slot];
            out["pending"] = plater->is_background_process_update_scheduled();
            out["multi"] = multi_nozzle_diameter_mode_enabled(config);
            out["valid"] = plate->is_slice_result_valid();
            out["exportable"] = plate->is_slice_result_ready_for_export();
            out["preview"] = plater->is_preview_shown();
        } catch (const std::exception& e) {
            out["ret"] = 1;
            out["error"] = e.what();
        }
        Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
    });
    return -1;
}

static int trigger_flowrate_calibration(nlohmann::json arg, std::string&, std::string&)
{
    call_when_target_eventloop_exec("trigger_flowrate_calibration", arg, [](nlohmann::json j) {
        nlohmann::json out;
        try {
            auto* plater = wxGetApp().plater();
            const int pass = j.at("pass").get<int>();
            if (!plater || (pass != 1 && pass != 2))
                throw std::runtime_error("Expected an active plater and flow calibration pass 1 or 2");
            plater->calib_flowrate(pass);
            out["object_count"] = plater->model().objects.size();
        } catch (const std::exception& e) {
            out["ret"] = 1;
            out["error"] = e.what();
        }
        Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
    });
    return -1;
}

static int reset_project_cmd(nlohmann::json arg, std::string& payload, std::string& error)
{
    call_when_target_eventloop_exec("reset_project", arg, [](nlohmann::json j) {
        nlohmann::json out;
        try {
            bool        skip_confirm = j.value("skip_confirm", true); // Default: skip confirmation
            bool        silent       = j.value("silent", true);       // Default: run silently without switching UI
            std::string project_name = j.value("project_name", "");
            int         rc           = -1;
            if (project_name.empty()) {
                rc = wxGetApp().plater()->new_project(skip_confirm, silent);
            } else {
                rc = wxGetApp().plater()->new_project(skip_confirm, silent, project_name);
            }

            out["ret"]          = (rc == wxID_CANCEL) ? 1 : 0;
            out["result_code"]  = rc; // wxID_YES / wxID_CANCEL
            out["skip_confirm"] = skip_confirm;
            out["silent"]       = silent;
            if (rc == wxID_CANCEL)
                out["error"] = "cancelled by confirm dialog";
            else
                out["code_explanation"] = "5103 means wxID_YES.";
        } catch (const std::exception& e) {
            out["ret"]   = 1;
            out["error"] = e.what();
        }
        Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
    });
    return -1; // Async: real response sent later in callback
}

static int is_capture_mode(nlohmann::json arg, std::string& payload, std::string& error)
{
    nlohmann::json output;
    output["enable"] = status.capture_mode? 1:0;
    payload = output.dump(-1, ' ', true);
    return 0;
}

static int set_capture_mode(nlohmann::json arg, std::string& payload, std::string& error)
{ 
    int enable  = arg["enable"].get<int>();
    status.capture_mode = enable == 0? false:true;
    wxGetApp().plater()->set_current_canvas_as_dirty();
    wxGetApp().plater()->get_current_canvas3D()->render();

    call_when_event_spread("canvas_render_finished", arg, [](nlohmann::json arg) {
        nlohmann::json output;
        output["ret"] = 0;
        Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
    });
    return -1;
}

static int get_widget_geometry(nlohmann::json arg, std::string& payload, std::string& error)
{
    int x = -1, y = -1, w = -1, h = -1;
    int widget_id       = arg["widget_id"].get<int>();
    if  (widget_id == 0x01) { // BBL
        auto size = wxGetApp().mainframe->topbar()->GetSize();
        auto pos = wxGetApp().mainframe->topbar()->GetPosition();
        x         = pos.x;
        y         = pos.y;
        w         = size.x;
        h         = size.y;
        
    } 
    else if (widget_id == 0x02)
    {
        auto size = wxGetApp().plater()->get_current_canvas3D()->get_canvas_size();
        w         = size.get_width();
        h         = size.get_height();
    }
    nlohmann::json ret;
    ret["x"] = x;
    ret["y"] = y;
    ret["w"] = w;
    ret["h"] = h;
    payload = ret.dump(0, ' ', -1);
    return 0;
}

static int new_project(nlohmann::json arg, std::string& payload, std::string& error)
{
    call_when_target_eventloop_exec("new_project", arg, [](nlohmann::json arg) {
        wxGetApp().plater()->new_project();
        nlohmann::json output;
        output["ret"] = 0;
        Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
    });
    return -1;
}
static int trigger_arrange_current_plate(nlohmann::json arg, std::string&, std::string&)
{
    call_when_target_eventloop_exec("trigger_arrange_current_plate", arg, [](nlohmann::json) {
        nlohmann::json out;
        try {
            auto* plater = wxGetApp().plater();
            if (!enable_test || !plater || !plater->can_arrange() || plater->m_arrange_running.load())
                throw std::runtime_error("No idle project to arrange");
            auto* plate = plater->get_partplate_list().get_curr_plate();
            if (!plate || plate->is_locked() || !plate->has_objects_for_arrange())
                throw std::runtime_error("Current plate is locked or empty");
            // Use the plate button's handler, including deferred tower refresh and the job guard.
            const int hover = plate->get_index() * PartPlate::GRABBER_COUNT + PartPlate::e_at_lay;
            if (plater->select_plate_by_hover_id(hover) != 0)
                throw std::runtime_error("Current plate arrangement rejected");
            out = {{"ret", 0}, {"status", "requested"}};
        } catch (const std::exception& e) {
            out = {{"ret", 1}, {"error", e.what()}};
        }
        Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
    });
    return -1;
}

static int inspect_current_plate_arrangement(nlohmann::json arg, std::string&, std::string&)
{
    call_when_target_eventloop_exec("inspect_current_plate_arrangement", arg, [](nlohmann::json) {
        nlohmann::json out;
        try {
            auto* plater = wxGetApp().plater();
            if (!enable_test || !plater || !plater->canvas3D())
                throw std::runtime_error("Prepare canvas is unavailable");
            auto& plates = plater->get_partplate_list();
            auto* plate = plates.get_curr_plate();
            if (!plate)
                throw std::runtime_error("No current plate");
            const bool busy = plater->m_arrange_running.load() || !plater->get_ui_job_worker().is_idle() ||
                              plater->is_tower_validation_pending();
            out = {{"ret", 0}, {"busy", busy}, {"plate_index", plate->get_index()}, {"plate_count", plates.get_plate_count()}};
            if (!busy) {
                const auto& settings = plater->canvas3D()->get_arrange_settings();
                out["distance"] = settings.distance;
                out["rotate"] = settings.enable_rotation;
                // Observe the prepare scene without switching plates or requesting a reload.
                if (plater->is_view3D_shown()) {
                    out["background_update_pending"] = plater->is_background_process_update_scheduled();
                    auto& towers = out["visible_tower_plates"];
                    towers = nlohmann::json::array();
                    for (const auto* volume : plater->get_view3D_canvas3D()->get_volumes().volumes)
                        if (volume && volume->is_wipe_tower && volume->is_active && volume->model.is_initialized())
                            towers.push_back(volume->object_idx() - 1000);
                }
                const auto& bundle = *wxGetApp().preset_bundle;
                out["printer"] = bundle.printers.get_selected_preset_name();
                for (const char* key : {"wipe_tower_x", "wipe_tower_y"})
                    if (const auto* values = bundle.project_config.option<ConfigOptionFloats>(key))
                        out[key] = values->values;
                out["wipe_tower_rotation_angle"] = bundle.full_config().opt_float("wipe_tower_rotation_angle");
                out["instances"] = nlohmann::json::array();
                const auto& objects = plater->model().objects;
                for (size_t i = 0; i < objects.size(); ++i) {
                    const auto* object = objects[i];
                    for (size_t j = 0; j < object->instances.size(); ++j) {
                        const auto& p = object->instances[j]->get_offset();
                        out["instances"].push_back({{"name", object->name}, {"inside", plate->contain_instance_totally(int(i), int(j))},
                                                    {"x", p.x()}, {"y", p.y()}});
                    }
                }
                if (auto tower = get_wipe_tower_arrangepoly(*plater)) {
                    const auto polygon = tower->transformed_poly();
                    for (const auto& pt : polygon.contour.points)
                        out["tower"].push_back({unscale<double>(pt.x()), unscale<double>(pt.y())});
                }
            }
        } catch (const std::exception& e) {
            out = {{"ret", 1}, {"error", e.what()}};
        }
        Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
    });
    return -1;
}

static int move_model_instance(nlohmann::json arg, std::string& payload, std::string& error)
{
    call_when_target_eventloop_exec("move_model_instance", arg, [](nlohmann::json arg) {
        nlohmann::json output;
        try {
            auto plater = wxGetApp().plater();
            if (plater == nullptr) {
                output["ret"] = 1;
                output["error"] = "plater is null";
                Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
                return;
            }

            Model& model = plater->model();
            size_t object_index = arg.value("object_index", 0);
            size_t instance_index = arg.value("instance_index", 0);
            if (object_index >= model.objects.size()) {
                output["ret"] = 1;
                output["error"] = "object_index out of range";
                Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
                return;
            }

            ModelObject* object = model.objects[object_index];
            if (object == nullptr || instance_index >= object->instances.size()) {
                output["ret"] = 1;
                output["error"] = "instance_index out of range";
                Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
                return;
            }

            ModelInstance* instance = object->instances[instance_index];
            Vec3d old_offset = instance->get_offset();
            Vec3d delta(
                arg.value("delta_x", 10.0),
                arg.value("delta_y", 0.0),
                arg.value("delta_z", 0.0)
            );
            Vec3d new_offset = old_offset + delta;
            instance->set_offset(new_offset);
            object->invalidate_bounding_box();
            plater->changed_objects({object_index});
            plater->set_current_canvas_as_dirty();
            plater->get_current_canvas3D()->render();

            output["ret"] = 0;
            output["object_index"] = object_index;
            output["instance_index"] = instance_index;
            output["old_offset"] = {old_offset.x(), old_offset.y(), old_offset.z()};
            output["new_offset"] = {new_offset.x(), new_offset.y(), new_offset.z()};
        } catch (const std::exception& e) {
            output["ret"] = 1;
            output["error"] = std::string("move_model_instance exception: ") + e.what();
        } catch (...) {
            output["ret"] = 1;
            output["error"] = "move_model_instance unknown error";
        }
        Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
    });
    return -1;
}
static int trigger_slice(nlohmann::json arg, std::string& payload, std::string& error)
{
    const auto started_at = std::chrono::steady_clock::now();
    call_when_target_eventloop_exec("trigger_slice", arg, [started_at](nlohmann::json arg) {
        static const std::string slice_completed_event     = "slice_all_completed";
        static const std::string render_event              = "canvas_render_finished";
        bool                     slice_callback_registered = false;
        std::string              callback_cmd;
        auto                     response_sent = std::make_shared<bool>(false);

        try {
            callback_cmd    = arg.at("cmd").get<std::string>();
            auto* plater    = wxGetApp().plater();
            auto* mainframe = wxGetApp().mainframe;
            if (plater == nullptr || mainframe == nullptr)
                throw std::runtime_error("plater or mainframe is not available");

            // Slice All never emits a completion event for an empty project.
            if (plater->model().objects.empty())
                throw std::runtime_error("Cannot slice an empty project");

            call_when_event_spread(slice_completed_event, arg, [started_at, response_sent](nlohmann::json completed_arg) {
                bool        render_callback_registered = false;
                std::string render_callback_cmd;
                try {
                    if (*response_sent)
                        return;

                    render_callback_cmd = completed_arg.at("cmd").get<std::string>();
                    const std::string completion_status = completed_arg.value("param", std::string());
                    if (completion_status != "success")
                        throw std::runtime_error("slicing did not complete successfully: " + completion_status);

                    auto* plater = wxGetApp().plater();
                    if (plater == nullptr)
                        throw std::runtime_error("plater is not available after slicing");
                    if (!plater->is_preview_shown())
                        throw std::runtime_error("Preview is not the current canvas after slicing");

                    auto* canvas = plater->get_preview_canvas3D();
                    if (canvas == nullptr || canvas->get_canvas_type() != GLCanvas3D::ECanvasType::CanvasPreview)
                        throw std::runtime_error("Preview canvas is not available");
                    if (!canvas->is_rendering_enabled())
                        throw std::runtime_error("Preview rendering is disabled");

                    call_when_event_spread(render_event, completed_arg, [started_at, response_sent](nlohmann::json) {
                        if (*response_sent)
                            return;
                        *response_sent = true;
                        const auto duration_ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - started_at).count();

                        nlohmann::json response;
                        response["ret"]         = 0;
                        response["error"]       = "OK";
                        response["status"]      = "sliced";
                        response["duration_ms"] = duration_ms;
                        Test::Visitor().call_cmd("cmd_respone", response.dump(-1, ' ', true));
                    });
                    render_callback_registered = true;

                    canvas->set_as_dirty();
                    canvas->render();
                    if (!*response_sent) {
                        remove_event_spread_callbacks_for_cmd(render_event, render_callback_cmd);
                        render_callback_registered = false;
                        throw std::runtime_error("Preview render did not reach canvas_render_finished");
                    }
                } catch (const std::exception& e) {
                    if (render_callback_registered)
                        remove_event_spread_callbacks_for_cmd(render_event, render_callback_cmd);
                    if (*response_sent)
                        return;
                    *response_sent = true;
                    nlohmann::json response;
                    response["ret"]   = 1;
                    response["error"] = std::string("trigger_slice exception: ") + e.what();
                    Test::Visitor().call_cmd("cmd_respone", response.dump(-1, ' ', true));
                } catch (...) {
                    if (render_callback_registered)
                        remove_event_spread_callbacks_for_cmd(render_event, render_callback_cmd);
                    if (*response_sent)
                        return;
                    *response_sent = true;
                    nlohmann::json response;
                    response["ret"]   = 1;
                    response["error"] = "trigger_slice unknown error";
                    Test::Visitor().call_cmd("cmd_respone", response.dump(-1, ' ', true));
                }
            });
            slice_callback_registered = true;

            mainframe->slice_plate(MainFrame::eSliceAll); // Default: slice all plates
        } catch (const std::exception& e) {
            if (slice_callback_registered)
                remove_event_spread_callbacks_for_cmd(slice_completed_event, callback_cmd);
            if (*response_sent)
                return;
            *response_sent = true;
            nlohmann::json response;
            response["ret"]   = 1;
            response["error"] = std::string("trigger_slice exception: ") + e.what();
            Test::Visitor().call_cmd("cmd_respone", response.dump(-1, ' ', true));
        } catch (...) {
            if (slice_callback_registered)
                remove_event_spread_callbacks_for_cmd(slice_completed_event, callback_cmd);
            if (*response_sent)
                return;
            *response_sent = true;
            nlohmann::json response;
            response["ret"]   = 1;
            response["error"] = "trigger_slice unknown error";
            Test::Visitor().call_cmd("cmd_respone", response.dump(-1, ' ', true));
        }
    });
    return -1; // Async: respond after the first Preview frame has been rendered
}

static int trigger_slice_plate(nlohmann::json arg, std::string& payload, std::string& error)
{
    call_when_target_eventloop_exec("trigger_slice_plate", arg, [](nlohmann::json arg) {
        nlohmann::json output;
        try {
            auto* plater    = wxGetApp().plater();
            auto* mainframe = wxGetApp().mainframe;
            if (plater == nullptr || mainframe == nullptr) {
                throw std::runtime_error("plater or mainframe object is nullptr");
            }

            const int plate_number = arg.at("plate_number").get<int>();
            const int plate_count  = plater->get_partplate_list().get_plate_count();
            if (plate_number < 1 || plate_number > plate_count) {
                output["ret"]          = 1;
                output["error"]        = "plate_number out of range";
                output["plate_number"] = plate_number;
                output["plate_count"]  = plate_count;
                Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
                return;
            }

            const int plate_index = plate_number - 1;
            auto*     plate       = plater->get_partplate_list().get_plate(plate_index);
            if (plate == nullptr || plate->empty() || !plate->has_printable_instances()) {
                output["ret"]          = 1;
                output["error"]        = "target plate has no printable model";
                output["plate_number"] = plate_number;
                output["plate_index"]  = plate_index;
                Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
                return;
            }

            if (plater->select_plate(plate_index) != 0) {
                output["ret"]          = 1;
                output["error"]        = "failed to select target plate";
                output["plate_number"] = plate_number;
                output["plate_index"]  = plate_index;
                Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
                return;
            }

            call_when_event_spread("slice_started", arg, [](nlohmann::json started_arg) {
                status.set_cmd_status("trigger_slice_plate", Status::Unfinished);
                nlohmann::json started_output;
                const int     started_plate_number = started_arg.at("plate_number").get<int>();
                started_output["ret"]          = 0;
                started_output["plate_number"] = started_plate_number;
                started_output["plate_index"]  = started_plate_number - 1;
                Test::Visitor().call_cmd("cmd_respone", started_output.dump(-1, ' ', true));
            });

            mainframe->slice_plate(MainFrame::eSlicePlate);
        } catch (const std::exception& e) {
            output["ret"]   = 1;
            output["error"] = e.what();
            Test::Visitor().call_cmd("cmd_respone", output.dump(-1, ' ', true));
        }
    });
    return -1;
}

static int inspect_slice_save(nlohmann::json arg, std::string&, std::string&)
{
    call_when_target_eventloop_exec("inspect_slice_save", arg, [](nlohmann::json j) {
        nlohmann::json out;
        auto* frame = wxGetApp().mainframe;
        if (!enable_test || !frame || !frame->plater() || !frame->topbar()) {
            out = {{"ret", 1}, {"error", "Project toolbar unavailable"}};
        } else {
            const bool slicing = frame->plater()->is_background_process_slicing();
            out = {{"ret", 0}, {"slicing", slicing}, {"save", frame->can_save()},
                   {"save_as", frame->can_save_as()}, {"toolbar", frame->topbar()->GetSaveProjectItemEnabled()}};
            out["slice_enabled"] = frame->m_slice_btn && frame->m_slice_btn->IsEnabled();
            if (slicing && j.value("cancel", false))
                out["cancelled"] = frame->plater()->cancel_background_slicing();
            else if (slicing && j.value("press_save", false)) {
                wxKeyEvent key(wxEVT_CHAR_HOOK);
                key.m_keyCode = 'S';
#ifdef __WXOSX__
                key.SetMetaDown(true);
#else
                key.SetControlDown(true);
#endif
                out["handled"] = frame->GetEventHandler()->ProcessEvent(key);
            }
        }
        Test::Visitor().call_cmd("cmd_respone", out.dump(-1, ' ', true));
    });
    return -1;
}

static int get_slicing_progress(nlohmann::json arg, std::string& payload, std::string& error)
{
    call_when_target_eventloop_exec("get_slicing_progress", arg, [](nlohmann::json arg) {
        nlohmann::json ret;
        auto*          nm = wxGetApp().notification_manager();
        if (!nm) {
            ret["ret"]   = 1;
            ret["error"] = "no notification manager";
        } else {
            auto*  plater              = wxGetApp().plater();
            bool   all_plate_finished  = true;
            size_t slicable_plate_cnt  = 0;
            auto   plate_count         = plater->get_partplate_list().get_plate_count();
            int    begin_plate_index   = 0;
            int    end_plate_index     = plate_count;

            if (arg.contains("plate_number")) {
                if (!arg["plate_number"].is_number_integer()) {
                    ret["ret"]   = 1;
                    ret["error"] = "plate_number must be an integer";
                    Test::Visitor().call_cmd("cmd_respone", ret.dump(-1, ' ', true));
                    return;
                }
                const int plate_number = arg["plate_number"].get<int>();
                if (plate_number < 1 || plate_number > plate_count) {
                    ret["ret"]   = 1;
                    ret["error"] = "plate_number out of range";
                    Test::Visitor().call_cmd("cmd_respone", ret.dump(-1, ' ', true));
                    return;
                }
                begin_plate_index = plate_number - 1;
                end_plate_index   = plate_number;
                ret["plate_number"] = plate_number;
            }

            for (int i = begin_plate_index; i < end_plate_index; ++i) {
                auto* plate = plater->get_partplate_list().get_plate(i);
                if (plate == nullptr || plate->empty() || !plate->has_printable_instances())
                    continue;
                ++slicable_plate_cnt;
                if (!plate->is_slice_result_ready_for_print()) {
                    all_plate_finished = false;
                    break;
                }
            }
            if (slicable_plate_cnt == 0)
                all_plate_finished = false;

            ret["ret"]                = 0;
            ret["progress"]           = nm->get_slicing_progress_snapshot();
            ret["all_plate_finished"] = all_plate_finished;
        }
        Test::Visitor().call_cmd("cmd_respone", ret.dump(-1, ' ', true));
    });
    return -1;
}

static int select_printer(nlohmann::json arg, std::string& payload, std::string& error)
{
    SidebarPrinter& bar = wxGetApp().plater()->sidebar_printer();
    std::vector<std::string> items = bar.texts_of_combo_printer();
    auto printer_name = arg["printer_name"].get<std::string>();
    int                     index        = -1;

    auto cur_preset_name = wxGetApp().preset_bundle->printers.get_selected_preset_name();
    if (cur_preset_name.find(printer_name) != std::string::npos)
    {
        return 0;
    }

    for (int i = 0; i < items.size(); ++i)
    {
        const auto& name = items[i];
        
        if (name == printer_name)
        {
            index = i;
            break;
        }
    }
    if (index == -1)
    {
        error = "no found printer";
        return 1;
    }

    bar.select_printer_preset(items[index], index);
    // Pending 
    respone_on_next_eventloop("select_printer", 0);
    return -1;
}

static int binding_phy_printer(nlohmann::json arg, std::string& payload, std::string& error)
{ 
    std::this_thread::sleep_for(std::chrono::milliseconds(3000));
    call_when_target_eventloop_exec("binding_phy_printer", arg, 
        [](nlohmann::json arg) 
        {
            auto ip_address = arg["ip_or_name"].get<std::string>();
            if (wxGetApp().obj_list()->bind_phy_printer_by_ip_or_name(ip_address)) {
                wxGetApp().plater()->set_current_canvas_as_dirty();
                wxGetApp().plater()->get_current_canvas3D()->render();

                call_when_event_spread("canvas_render_finished", arg, [](nlohmann::json arg) {
                    // Pending
                    respone_on_next_eventloop("binding_phy_printer11", 0);
                });
            } 
            else
                respone_on_next_eventloop("binding_phy_printer22", 1, "not ip found");
        });
    return -1;
} 

static int trigger_send_to_print(nlohmann::json arg, std::string& payload, std::string& error)
{
    auto type = arg["type"].get<std::string>();
    if (type == "single") {
        wxCommandEvent e(EVT_GLTOOLBAR_SEND_TO_LOCAL_NET_PRINTER);
        wxPostEvent(wxGetApp().plater(), e);
    } else {
        wxCommandEvent e(EVT_GLTOOLBAR_PRINT_MULTI_MACHINE);
        wxPostEvent(wxGetApp().plater(), e);
    }
    call_when_event_spread("sendToPrint_loaded", arg, [](nlohmann::json arg) {
        nlohmann::json ret;
        ret["ret"] = 0;
        Test::Visitor().call_cmd("cmd_respone", ret.dump(-1, ' ', true));
    });    
    return -1;
}

static int close_send_to_print(nlohmann::json arg, std::string& payload, std::string& error)
{
    call_when_target_eventloop_exec("close_send_to_print", arg, [](nlohmann::json arg) {
        std::string web_name = "SentToPrinter";
        DM::Apps    apps;
        DM::AppMgr::Ins().GetAppsByName(web_name, apps);
        if (apps.empty()) {
            nlohmann::json ret;
            ret["ret"]   = 1;
            ret["error"] = "no found webview";
            Test::Visitor().call_cmd("cmd_respone", ret.dump(-1, ' ', true));
        } else {
            apps[0].browser->GetParent()->Close();
            nlohmann::json ret;
            ret["ret"]   = 0;
            Test::Visitor().call_cmd("cmd_respone", ret.dump(-1, ' ', true));
        }
    });
    return -1;
}

static int exec_js_in_webview(nlohmann::json arg, std::string& payload, std::string& error)
{
    call_when_target_eventloop_exec("exec_js_in_webview", arg, [](nlohmann::json arg) {
        auto which_webview = arg["which_webview"].get<std::string>();
        std::string js_script;
        if (arg.find("js_script_localtion") != arg.end())
        {
            auto js_script_localtion = arg["js_script_localtion"].get<std::string>();
            fstream fs(js_script_localtion, std::ios::in);
            if (!fs.is_open())
            {
                nlohmann::json ret;
                ret["ret"]   = 1;
                ret["error"] = "cannot open js script file";
                Test::Visitor().call_cmd("cmd_respone", ret.dump(-1, ' ', true));
                return;
            }
            std::stringstream ssbuffer;
            ssbuffer << fs.rdbuf();
            js_script = std::move(ssbuffer.str());
            fs.close();
        }
        else
        {
            js_script = arg["js_script"].get<std::string>();
        }

        DM::Apps apps;
        DM::AppMgr::Ins().GetAppsByName(which_webview, apps);
        if (apps.empty()) {
            nlohmann::json ret;
            ret["ret"] = 1;
            ret["error"] = "no found webview";
            Test::Visitor().call_cmd("cmd_respone", ret.dump(-1, ' ', true));
        } 
        else
        {
            WebView::RunScript(apps[0].browser, js_script);
        }
            
    });
    // pending
    call_when_event_spread("test_exec_js_respone", arg, [](nlohmann::json arg) {
        nlohmann::json ret;
        ret["ret"] = 0;
        auto paramstr = arg["param"].get<std::string>();
        nlohmann::json param     = nlohmann::json::parse(arg["param"].get<std::string>());
        ret["arg"] = param["arg"];
        Test::Visitor().call_cmd("cmd_respone", ret.dump(-1, ' ', true));
    });
    return -1;
}

static int is_ban_dialog(nlohmann::json arg, std::string& payload, std::string& error) 
{ 
    payload = status.ban_dialog ? "y" : "n";
    return 0; 
}

static int ban_dialog(nlohmann::json arg, std::string& payload, std::string& error)
{
    status.ban_dialog = true;
    return 0;
}

static int allow_dialog(nlohmann::json arg, std::string& payload, std::string& error)
{
    status.ban_dialog = false;
    return 0;
}

static int set_process_paramter(nlohmann::json arg, std::string& payload, std::string& error)
{
    auto callback = [](nlohmann::json arg)
    {
        std::string error;
        TabPrint* process_tab = nullptr;
        for (auto tab : wxGetApp().tabs_list) {
            if (tab->title() == _(L("Process"))) {
                process_tab = dynamic_cast<TabPrint*>(tab);
                break;
            }
        }
        if (process_tab == nullptr) {
            error = "not found process tab, checked it";
            respone_on_next_eventloop("set_process_paramter", 1, error);
            return;
        }

        auto which_page       = arg["which_page"].get<std::string>();
        auto paramter_kv_list = arg["paramter_list"];

        if (paramter_kv_list.empty()) {
            error = "empty paramters list";
            respone_on_next_eventloop("set_process_paramter", 1, error);
            return;
        }

        std::unordered_map<std::string, std::string> kv_hash;
        for (auto paramter_kv_pair : paramter_kv_list) {
            auto key   = paramter_kv_pair["key"].get<std::string>();
            auto value = paramter_kv_pair["value"].get<std::string>();
            kv_hash.insert({key, value});
        }

        const auto&                                        pages = process_tab->get_pages();
        std::unordered_map<std::string, std::string> invaild_kv;
        for (auto& page : pages) {
            if (!which_page.empty()) {
                if (page->title() != which_page)
                    continue;
            }
            process_tab->select_item(page->title());
            for (auto& optgroup : page->m_optgroups) {
                for (auto opt : optgroup->opt_map()) {
                    auto key = opt.second.first;
                    if (kv_hash.find(key) == kv_hash.end())
                        continue;

                    auto field = optgroup->get_field(key);
                    if (dynamic_cast<TextCtrl*>(field)) {
                        auto v = wxString(kv_hash[key]);
                        optgroup->set_value(key, v);
                        field->m_on_change(key, field->get_value());
                    } else if (dynamic_cast<GUI::ColourPicker*>(field) || dynamic_cast<GUI::StaticText*>(field)) {
                        optgroup->set_value(key, kv_hash[key]);
                        field->m_on_change(key, field->get_value());
                    } else if (dynamic_cast<GUI::SliderCtrl*>(field) || dynamic_cast<GUI::SpinCtrl*>(field) ||
                               dynamic_cast<GUI::Choice*>(field)) {
                        int v = std::stoi(kv_hash[key]);
                        optgroup->set_value(key, v);
                        field->m_on_change(key, field->get_value());
                    } else if (dynamic_cast<GUI::PointCtrl*>(field)) {
                        auto point_inx = kv_hash[key].find(',');
                        int  x         = std::stoi(kv_hash[key].substr(point_inx));
                        int  y         = std::stoi(kv_hash[key].substr(point_inx, kv_hash[key].size() - point_inx));
                        auto v         = Vec2d{x, y};
                        optgroup->set_value(key, v);
                        field->m_on_change(key, field->get_value());
                    } else if (dynamic_cast<GUI::CheckBox*>(field)) {
                        bool v = kv_hash[key] == "true" ? true : false;
                        optgroup->set_value(key, v);
                        field->m_on_change(key, field->get_value());
                    } else {
                        invaild_kv.insert({key, kv_hash[key]});
                    }

                    kv_hash.erase(key);
                    if (kv_hash.empty()) {
                        // finished
                        goto end;
                    }
                }
            }
        }

    end:
        if (!invaild_kv.empty()) {
            std::string invaild_kv_msg = "had invaild type paramter: ";
            for (auto kv : invaild_kv) {
                invaild_kv_msg.append("  ");
                invaild_kv_msg.append(kv.first);
                invaild_kv_msg.append("=>");
                invaild_kv_msg.append(kv.second);
            }
            error = invaild_kv_msg;
        }
        if (!kv_hash.empty()) {
            std::string remain_kv_msg = "had not found paramter: ";
            for (auto kv : kv_hash) {
                remain_kv_msg.append("  ");
                remain_kv_msg.append(kv.first);
                remain_kv_msg.append("=>");
                remain_kv_msg.append(kv.second);
            }
            error.append(remain_kv_msg);
        }

        nlohmann::json ret;
        if (!error.empty())
        {
            ret["ret"]   = 1;
            ret["error"] = error;
            Test::Visitor().call_cmd("cmd_respone", ret.dump(-1, ' ', true));
            //respone_on_next_eventloop("set_process_paramter", 1, error);
        }
        else
        {
            ret["ret"] = 0;
            Test::Visitor().call_cmd("cmd_respone", ret.dump(-1, ' ', true));
            //respone_on_next_eventloop("set_process_paramter", 0);
        }
    };

    call_when_target_eventloop_exec("set_process_paramter", arg, callback);

    return -1;
}

#include "GpuPaintTestCommands.ipp"

void TestHelper::register_cmd() 
{ 
    // cp internal module uses cmds that return std::string; they are not exposed over socket
    m_inner_cmd2func["is_capture_mode"] = is_capture_mode;
    m_inner_cmd2func["event_spread"]   = event_spread;
    m_inner_cmd2func["is_ban_dialog"]     = is_ban_dialog;
    m_inner_cmd2func["ban_dialog"]        = ban_dialog;
    m_inner_cmd2func["allow_dialog"]      = allow_dialog;
    // socket-exposed cmds are for external processes, usually without return value
    m_cmd2func["cmd_respone"]          = cmd_respone_wrapper;
    m_cmd2func["handle_app_cmd"]       = handle_app_cmd;
    m_cmd2func["capture"]              = capture;
    m_cmd2func["capture_plate_overview"] = capture_plate_overview_cmd;
    m_cmd2func["set_capture_mode"]     = set_capture_mode;
    m_cmd2func["ping"]                 = empty_respone;
    m_cmd2func["trigger_load_project"] = trigger_load_project;
    m_cmd2func["query_status"]         = query_status; // status
    m_cmd2func["probe_filament_import"] = probe_filament_import;
    m_cmd2func["inspect_filament_sync_labels"] = inspect_filament_sync_labels;
    m_cmd2func["app_ready"]            = app_ready;
    m_cmd2func["get_widget_geometry"]  = get_widget_geometry;
    m_cmd2func["new_project"]          = new_project;
    m_cmd2func["trigger_arrange_current_plate"] = trigger_arrange_current_plate;
    m_cmd2func["inspect_current_plate_arrangement"] = inspect_current_plate_arrangement;
    m_cmd2func["move_model_instance"]  = move_model_instance;
    m_cmd2func["trigger_slice"]        = trigger_slice;
    m_cmd2func["trigger_slice_plate"]  = trigger_slice_plate;
    m_cmd2func["get_slicing_progress"] = get_slicing_progress;
    m_cmd2func["inspect_slice_save"] = inspect_slice_save;
    m_cmd2func["select_printer"]       = select_printer;
    m_cmd2func["binding_phy_printer"]  = binding_phy_printer;
    m_cmd2func["trigger_send_to_print"] = trigger_send_to_print;
    m_cmd2func["close_send_to_print"]   = close_send_to_print;
    m_cmd2func["exec_js_in_webview"]    = exec_js_in_webview;
    m_cmd2func["set_process_paramter"]  = set_process_paramter;

    // LHX TODO: refactor and document these additional commands
    m_cmd2func["trigger_load_project2"] = trigger_load_project2;
    m_cmd2func["click_button"]          = click_button_cmd;
    m_cmd2func["export_gcode"]          = export_gcode_cmd;
    m_cmd2func["inspect_filament_guide"] = inspect_filament_guide;
    m_cmd2func["preview_filament"]     = preview_filament;
    m_cmd2func["trigger_flowrate_calibration"] = trigger_flowrate_calibration;
    m_cmd2func["reset_project"]         = reset_project_cmd;
    m_cmd2func["get_error"]         = get_error_cmd;
    m_cmd2func["gpu_paint_test"]    = gpu_paint_test_cmd;
}

} // namespace Test
