#include "MCPChatPanel.hpp"
#include "AIConversationStore.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "libslic3r/Utils.hpp"
#include <wx/utils.h>
#include <wx/time.h>
namespace Slic3r { namespace GUI {
static std::string NewAIHistoryRequestId()
{
    static std::atomic<unsigned long long> sequence{0};
    static const std::string process = std::to_string(wxGetProcessId()) + "-" + std::to_string(wxGetUTCTimeMillis().GetValue());
    return "history-" + process + "-" + std::to_string(++sequence);
}
std::string MCPChatPanel::CurrentAIConversationScope()
{
    const auto& user = wxGetApp().get_user();
    std::string scope;
    if (!m_gateway_user_id.empty() && !m_gateway_user_token.empty() &&
        user.userId == m_gateway_user_id && !user.token.empty()) {
        const auto* config = wxGetApp().app_config;
        const std::string region = config ? config->get("region") : "China";
        std::string environment = m_cxagent_api_base;
        while (!environment.empty() && environment.back() == '/') environment.pop_back();
        // Use the exact host-configured endpoint, including local development ports.
        // The page's untrusted per-request API override cannot choose the storage scope.
        scope = AIConversationStore::scope_key(region.empty() ? "China" : region, user.userId, environment);
    }
    if (scope != m_conversation_scope) {
        m_conversation_scope = scope;
        ++m_conversation_scope_generation;
    }
    return scope;
}
void MCPChatPanel::HandleAIConversationStore(const nlohmann::json& data)
{
    using Json = nlohmann::json;
    if (!data.is_object()) return;
    const auto request = data.find("request_id");
    if (request == data.end() || !request->is_string() || request->get_ref<const std::string&>().empty() ||
        request->get_ref<const std::string&>().size() > 160) return;
    const auto request_id = request->get<std::string>();
    const auto scope = CurrentAIConversationScope();
    if (scope.empty()) {
        SendCommandToJS("ai_conversation_store_result", {{"request_id", request_id}, {"ok", false},
            {"scope_key", ""}, {"error", {{"code", "LOGIN_REQUIRED"}, {"message", "Sign in to read this account's local AI history."}}}});
        return;
    }
    if (data.dump().size() > 9 * 1024 * 1024) {
        SendCommandToJS("ai_conversation_store_result", {{"request_id", request_id}, {"ok", false},
            {"scope_key", scope}, {"error", {{"code", "INVALID_RECORD"}, {"message", "History request is too large."}}}});
        return;
    }
    const auto generation = m_conversation_scope_generation;
    const auto page_generation = m_page_load_generation;
    const std::weak_ptr<int> lifetime = m_async_lifetime;
    const auto root = Slic3r::data_dir() + "/ai_conversations";
    static const auto instance = NewAIHistoryRequestId();
    AIConversationStore::submit(root, scope, instance, data,
        [this, lifetime, scope, generation, page_generation](Json result) {
            if (lifetime.expired()) return;
            wxGetApp().CallAfter([this, lifetime, scope, generation, page_generation, result = std::move(result)] {
                if (lifetime.expired() || !m_browser || m_shutting_down || page_generation != m_page_load_generation) return;
                const auto current = CurrentAIConversationScope();
                if (current != scope || generation != m_conversation_scope_generation) return;
                if (result.value("ok", false)) m_conversation_store_available = true;
                SendCommandToJS("ai_conversation_store_result", result);
            });
        });
}
void MCPChatPanel::RequestConversationFlushAndReload()
{
    if (!m_js_ready || !m_conversation_store_available) { LoadChatPage(); return; }
    // A WebView reload does not cancel an already dispatched native action.
    if (m_pending_slice_request.active || !m_pending_async_tool_calls.empty() || !m_pending_ai_send_calls_by_request.empty()) {
        SendCommandToJS("ai_conversation_reload_blocked", {{"code", "OPERATION_BUSY"}});
        return;
    }
    if (!m_conversation_flush_request.empty()) return;
    m_conversation_flush_request = "history-flush-" + std::to_string(wxGetUTCTimeMillis().GetValue());
    SendCommandToJS("ai_conversation_flush", {{"request_id", m_conversation_flush_request}, {"reason", "reload"}});
    m_conversation_flush_timer.StartOnce(10000);
}
void MCPChatPanel::RequestConversationFlushForClose(std::function<void(bool)> completion)
{
    if (!m_js_ready || !m_conversation_store_available) { completion(true); return; }
    if (!m_conversation_flush_request.empty() || m_pending_slice_request.active ||
        !m_pending_async_tool_calls.empty() || !m_pending_ai_send_calls_by_request.empty()) {
        completion(false);
        return;
    }
    m_conversation_close_completion = std::move(completion);
    m_conversation_close_locked = true;
    m_conversation_flush_request = "history-close-" + NewAIHistoryRequestId();
    SendCommandToJS("ai_conversation_flush", {{"request_id", m_conversation_flush_request}, {"reason", "close"}});
    m_conversation_flush_timer.StartOnce(10000);
}
void MCPChatPanel::CancelConversationClose()
{
    if (!m_conversation_close_locked) return;
    m_conversation_close_locked = false;
    SendCommandToJS("ai_conversation_flush_cancelled", {{"reason", "close"}});
}
void MCPChatPanel::FinishConversationFlush(bool success, const std::string& error_code)
{
    m_conversation_flush_timer.Stop();
    m_conversation_flush_request.clear();
    auto completion = std::move(m_conversation_close_completion);
    if (!success) {
        CancelConversationClose();
        SendCommandToJS("ai_conversation_reload_blocked", {{"code", error_code}});
    }
    if (completion) completion(success);
    else if (success) LoadChatPage();
}
void MCPChatPanel::HandleConversationFlushResult(const nlohmann::json& data)
{
    if (!data.is_object() || m_conversation_flush_request.empty() ||
        data.value("request_id", std::string()) != m_conversation_flush_request) return;
    const bool success = data.value("ok", false) && !m_pending_slice_request.active &&
        m_pending_async_tool_calls.empty() && m_pending_ai_send_calls_by_request.empty();
    FinishConversationFlush(success, "FLUSH_FAILED");
}
} }
