#include "slic3r/GUI/simple/AIConversationStore.hpp"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <chrono>
using Store = Slic3r::GUI::AIConversationStore;
using Json = nlohmann::json;
int main() {
    const auto root = std::filesystem::current_path() / std::filesystem::u8path("runtime-历史-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root);
    const auto scope = Store::scope_key("China", "test-account", "http://localhost:8787");
    const auto other = Store::scope_key("China", "other-account", "http://localhost:8787");
    auto call = [&](std::string action, std::string id = "", Json extra = Json::object(), std::string instance = "test-instance") {
        Json request = {{"request_id", "request"}, {"action", action}, {"conversation_id", id}, {"scope_key", scope}};
        request.update(extra); return Store::execute(root.u8string(), scope, instance, request);
    };
    Json record = {{"schema_version", 1}, {"conversation_id", "conversation_A"}, {"title", "A"}, {"kind", "chat"}, {"draft", "草稿"}, {"messages", Json::array({{{"role", "assistant"}, {"content", "hello"}, {"token", "MUST_NOT_PERSIST"}, {"actionResult", {{"apply", true}}}}})}};
    for (const auto* field : {"created_at", "updated_at", "last_opened_at", "summary"}) record[field] = "";
    record["scroll_anchor"] = {{"top", 0}, {"atBottom", true}};
    record["ui_state"] = {{"agentConversationStarted", true}};
    assert(call("list")["result"]["items"].empty());
    assert(!call("create", "../escape", {{"record", record}})["ok"].get<bool>());
    assert(call("create", "conversation_A", {{"record", record}, {"scope_key", other}})["error"]["code"] == "SCOPE_CHANGED");
    auto created = call("create", "conversation_A", {{"record", record}});
    assert(created["ok"] == true && created["result"]["record"]["revision"] == 1);
    assert(!created["result"]["record"]["messages"][0].contains("token"));
    assert(!created["result"]["record"]["messages"][0].contains("actionResult"));
    // The frontend compares saved payloads after a lost acknowledgement. Do not
    // invent metadata fields that would turn an unchanged chat into a new edit.
    auto expected = record;
    expected["messages"][0].erase("token"); expected["messages"][0].erase("actionResult");
    expected["revision"] = 1;
    assert(created["result"]["record"] == expected);
    auto presentation_record = record;
    presentation_record["conversation_id"] = "presentation_record";
    presentation_record["messages"][0]["historyCards"] = Json::array({{
        {"type", "recommendation"}, {"presentation", "parameters-v1"}, {"title", "推荐参数"},
        {"rows_heading", "修改内容"}, {"before_heading", "当前值"}, {"after_heading", "推荐值"},
        {"reasons", Json::array({"改善质量"})}, {"warnings", Json::array({"时间增加"})},
        {"exclusions", Json::array({"参数未启用"})}, {"actions", Json::array({"MUST_NOT_PERSIST"})},
        {"rows", Json::array({{{"key", "support_speed"}, {"label", "支撑速度"},
            {"group_key", "speed"}, {"group_label", "速度"}, {"before", "150 mm/s"}, {"after", "75 mm/s"},
            {"selected", "true"}, {"command", "MUST_NOT_PERSIST"}}})}
    }});
    assert(call("create", "presentation_record", {{"record", presentation_record}})["ok"] == true);
    auto display_card = call("load", "presentation_record")["result"]["record"]["messages"][0]["historyCards"][0];
    assert(display_card["presentation"] == "parameters-v1" && display_card["rows"][0]["group_label"] == "速度");
    assert(display_card["rows"][0]["after"] == "75 mm/s" && display_card["rows"][0]["selected"] == "true");
    assert(display_card["reasons"][0] == "改善质量" && display_card["exclusions"][0] == "参数未启用");
    assert(display_card.dump().find("MUST_NOT_PERSIST") == std::string::npos);
    assert(call("delete", "presentation_record", {{"expected_revision", 1}})["ok"] == true);
    record["draft"] = "changed";
    assert(call("save", "conversation_A", {{"record", record}, {"expected_revision", 0}})["error"]["code"] == "REVISION_CONFLICT");
    assert(call("save", "conversation_A", {{"record", record}, {"expected_revision", 1}})["result"]["record"]["revision"] == 2);
    assert(call("activate", "conversation_A")["ok"] == true);
    assert(call("list")["result"]["active_conversation_id"] == "conversation_A");
    auto second = record; second["conversation_id"] = "conversation_B";
    assert(call("create", "conversation_B", {{"record", second}})["ok"] == true);
    assert(call("activate", "conversation_B", Json::object(), "another-instance")["ok"] == true);
    assert(call("list")["result"]["active_conversation_id"] == "conversation_A");
    assert(call("list", "", Json::object(), "new-process")["result"]["active_conversation_id"] == "conversation_B");
    { std::ofstream corrupt(root / scope / "active_last.state"); corrupt << "{"; }
    assert(call("list", "", Json::object(), "new-process")["result"]["items"].size() == 2);
    assert(call("delete", "conversation_B")["error"]["code"] == "REVISION_CONFLICT");
    assert(call("delete", "conversation_B", {{"expected_revision", 0}})["error"]["code"] == "REVISION_CONFLICT");
    { std::ofstream corrupt(root / scope / "conversation_A.json"); corrupt << "{"; }
    auto recovered = call("load", "conversation_A");
    assert(recovered["result"]["recovered_from_backup"] == true && recovered["result"]["record"]["revision"] == 1);
    assert(call("save", "conversation_A", {{"record", record}, {"expected_revision", 1}})["error"]["code"] == "STORE_CORRUPT");
    assert(call("delete", "conversation_A")["error"]["code"] == "STORE_CORRUPT");
    assert(call("delete", "conversation_A", {{"corrupt", true}})["ok"] == true);
    assert(call("delete", "conversation_B", {{"expected_revision", 1}})["ok"] == true);
    assert(call("delete", "conversation_B")["ok"] == true);
    assert(call("create", "conversation_B", {{"record", second}})["error"]["code"] == "DELETED");
    assert(call("save", "conversation_B", {{"record", second}, {"expected_revision", 1}})["error"]["code"] == "DELETED");
    std::filesystem::remove_all(root);
    std::cout << "AI conversation storage checks passed (scope, Unicode, revision, credentials, active instance, corrupt backup, deletion).\n";
}
