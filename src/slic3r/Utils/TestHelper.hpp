#ifndef __test_helper_hpp_
#define __test_helper_hpp_

#include <string>

#include "nlohmann/json.hpp"
#ifdef __APPLE__
#include "slic3r/GUI/GpuSurfacePaint/Policy/MacPaintSupport.hpp"
#endif

namespace Test {

class CmdChannel;

extern bool enable_test;
inline thread_local bool confirm_import_printer = false;
#ifdef __APPLE__
// Scoped to the test-owned Preferences dialog, never the Metal device cache.
inline thread_local Slic3r::GUI::MacPaintIssue gpu_paint_preference_issue = Slic3r::GUI::MacPaintIssue::None;
#endif
// Reserved only after the GPU test driver explicitly isolates its owned process.
extern wxWindowID gpu_paint_test_mouse_event_id;

// Passive ImGui hit rectangles for the explicit test#157369 driver only.
// Ordinary UI runs neither retain rectangles nor expose a control command.
void gpu_paint_test_begin_ui_frame();
void gpu_paint_test_record_ui_rect(const std::string& id, float left, float top,
    float right, float bottom, bool enabled, bool selected = false);

void mark_app_ready();

enum class Button : wxWindowID {
    Slice       = 9000,
    ExportGCode = 9001
};

inline constexpr wxWindowID toWxWinId(Button b) noexcept { return static_cast<wxWindowID>(b); }

class TestHelper
{
    using Cmd_Type = int(nlohmann::json, std::string&, std::string&);

public:
    static TestHelper& instance()
    {
        static TestHelper ins(Test::enable_test);
        return ins;
    }
    std::function<std::string(std::string, std::string)> call_cmd = [](std::string, std::string) -> std::string {
        return "";
    }; // Singleton interface
    
private:
    TestHelper(bool enable);
    ~TestHelper();
    std::string call_cmd_inner(std::string cmd, std::string json_str);
    void register_cmd();
    void init_cmd_channel(short port);
    void cmd_respone(std::string cmd, nlohmann::json ret);

private:
    std::unordered_map<std::string, std::function<Cmd_Type>> m_cmd2func;
    std::unordered_map<std::string, std::function<Cmd_Type>> m_inner_cmd2func;
    CmdChannel* m_cmd_channel = nullptr;
};

inline void Init(bool enable)
{
    enable_test = enable;
    TestHelper::instance();
}

inline TestHelper& Visitor() { return TestHelper::instance(); }

inline void EVENT_SPREAD(std::string event_name, std::string param = "")
{
    if (Test::enable_test) {
        nlohmann::json output;
        output["event"] = event_name;
        output["param"] = param;
        Test::Visitor().call_cmd("event_spread", output.dump(-1, ' ', true));
    }
}

} // Test namespace
#endif // __test_helper_hpp_
