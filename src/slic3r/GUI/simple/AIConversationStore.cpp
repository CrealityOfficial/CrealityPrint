#include "AIConversationStore.hpp"
#include <boost/uuid/detail/sha1.hpp>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif
namespace Slic3r { namespace GUI { namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;
constexpr size_t max_record_bytes = 8 * 1024 * 1024;
struct StoreError : std::runtime_error {
    std::string code;
    StoreError(const char* c, const char* text) : std::runtime_error(text), code(c) {}
};
std::string digest(const std::string& value) {
    boost::uuids::detail::sha1 sha;
    sha.process_bytes(value.data(), value.size());
    unsigned int words[5]; sha.get_digest(words);
    std::ostringstream result;
    for (auto word : words) result << std::hex << std::setw(8) << std::setfill('0') << word;
    return result.str();
}
bool valid_id(const std::string& id) {
    return !id.empty() && id.size() <= 160 && std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}
std::string string_field(const Json& object, const char* field, size_t limit = 4096) {
    if (!object.contains(field)) return {};
    if (!object[field].is_string() || object[field].get_ref<const std::string&>().size() > limit)
        throw StoreError("INVALID_RECORD", "Invalid or oversized text field.");
    return object[field].get<std::string>();
}
// Persist the display model only, even if a newer or malformed page sends live cards.
Json display_fields(const Json& input, std::initializer_list<const char*> text_fields) {
    if (!input.is_object()) throw StoreError("INVALID_RECORD", "Invalid history display item.");
    Json result = Json::object();
    for (const auto* field : text_fields) if (input.contains(field)) result[field] = string_field(input, field, max_record_bytes);
    return result;
}
Json display_message(const Json& input) {
    auto result = display_fields(input, {"id", "role", "content", "displayText", "status", "diagnosticScenario"});
    if (!result.contains("role") || (result["role"] != "user" && result["role"] != "assistant" && result["role"] != "system"))
        throw StoreError("INVALID_RECORD", "Invalid historical message role.");
    for (const auto* field : {"isError", "diagnosticQuestion"}) if (input.contains(field)) {
        if (!input[field].is_boolean()) throw StoreError("INVALID_RECORD", "Invalid historical message flag.");
        result[field] = input[field];
    }
    if (input.contains("createdAt")) {
        if (!input["createdAt"].is_number()) throw StoreError("INVALID_RECORD", "Invalid message timestamp.");
        result["createdAt"] = input["createdAt"];
    }
    if (input.contains("historyCards")) {
        if (!input["historyCards"].is_array()) throw StoreError("INVALID_RECORD", "Invalid historical cards.");
        result["historyCards"] = Json::array();
        for (const auto& card : input["historyCards"]) {
            auto display = display_fields(card, {"type", "title", "text", "status", "presentation", "object_name",
                "rows_heading", "reasons_heading", "before_heading", "after_heading", "no_changes_text", "source_name", "baseline_name", "scope"});
            for (const auto* field : {"reasons", "warnings", "exclusions"}) if (card.contains(field)) {
                if (!card[field].is_array()) throw StoreError("INVALID_RECORD", "Invalid history display paragraphs.");
                display[field] = Json::array();
                for (const auto& paragraph : card[field]) {
                    if (!paragraph.is_string()) throw StoreError("INVALID_RECORD", "Invalid history display paragraph.");
                    display[field].push_back(paragraph);
                }
            }
            if (card.contains("rows")) {
                if (!card["rows"].is_array()) throw StoreError("INVALID_RECORD", "Invalid historical card rows.");
                display["rows"] = Json::array();
                for (const auto& row : card["rows"]) display["rows"].push_back(display_fields(row, {"label", "before", "after", "value", "key", "group_key", "group_label", "selected", "function", "reason", "impact", "summary", "severity", "severityLabel", "status", "message", "scope_label"}));
            }
            result["historyCards"].push_back(std::move(display));
        }
    }
    if (input.contains("references")) {
        if (!input["references"].is_array()) throw StoreError("INVALID_RECORD", "Invalid historical references.");
        result["references"] = Json::array();
        for (const auto& reference : input["references"]) {
            auto display = display_fields(reference, {"title", "url"});
            const auto url = display.value("url", std::string());
            if (url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0) result["references"].push_back(std::move(display));
        }
    }
    return result;
}
Json validate_record(const Json& input, const std::string& id) {
    if (!input.is_object() || input.dump().size() > max_record_bytes) throw StoreError("INVALID_RECORD", "History record is invalid or exceeds 8 MiB.");
    if (input.value("schema_version", 1) != 1) throw StoreError("UNSUPPORTED_SCHEMA", "Unsupported history schema version.");
    if (string_field(input, "conversation_id", 160) != id) throw StoreError("INVALID_RECORD", "Conversation identity does not match.");
    const std::string kind = string_field(input, "kind", 32);
    if (kind != "chat" && kind != "diagnostic") throw StoreError("INVALID_RECORD", "Unknown conversation kind.");
    Json record = {{"schema_version", 1}, {"conversation_id", id}, {"kind", kind}};
    for (const auto* field : {"title", "created_at", "updated_at", "last_opened_at", "summary"})
        record[field] = string_field(input, field);
    record["draft"] = string_field(input, "draft", 1024 * 1024);
    if (!input.contains("messages") || !input["messages"].is_array() || input["messages"].size() > 10000)
        throw StoreError("INVALID_RECORD", "Invalid message list.");
    record["messages"] = Json::array();
    for (const auto& message : input["messages"]) record["messages"].push_back(display_message(message));
    for (const auto* field : {"scroll_anchor", "ui_state"})
        if (input.contains(field) && !input[field].is_object()) throw StoreError("INVALID_RECORD", "Invalid conversation metadata.");
    if (input.contains("scroll_anchor")) {
        const auto& anchor = input["scroll_anchor"];
        record["scroll_anchor"] = Json::object();
        if (anchor.contains("top")) {
            if (!anchor["top"].is_number() || anchor["top"].get<double>() < 0) throw StoreError("INVALID_RECORD", "Invalid scroll anchor.");
            record["scroll_anchor"]["top"] = anchor["top"];
        }
        if (anchor.contains("atBottom")) {
            if (!anchor["atBottom"].is_boolean()) throw StoreError("INVALID_RECORD", "Invalid scroll anchor.");
            record["scroll_anchor"]["atBottom"] = anchor["atBottom"];
        }
    }
    if (input.contains("ui_state")) {
        const auto& ui = input["ui_state"];
        record["ui_state"] = Json::object();
        if (ui.contains("agentConversationStarted")) {
            if (!ui["agentConversationStarted"].is_boolean()) throw StoreError("INVALID_RECORD", "Invalid history UI flag.");
            record["ui_state"]["agentConversationStarted"] = ui["agentConversationStarted"];
        }
        if (ui.contains("agentImportScene")) record["ui_state"]["agentImportScene"] = string_field(ui, "agentImportScene", 64);
    }
    return record;
}
class ScopeLock {
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
#else
    int handle = -1;
#endif
public:
    explicit ScopeLock(const fs::path& path) {
#ifdef _WIN32
        handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) throw StoreError("STORE_BUSY", "History is being used by another CP instance, or cannot be locked.");
#else
        handle = ::open(path.c_str(), O_CREAT | O_RDWR, 0600);
        if (handle < 0 || flock(handle, LOCK_EX | LOCK_NB) != 0) {
            if (handle >= 0) ::close(handle);
            handle = -1;
            throw StoreError("STORE_BUSY", "History is being used by another CP instance, or cannot be locked.");
        }
#endif
    }
    ~ScopeLock() {
#ifdef _WIN32
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
#else
        if (handle >= 0) { flock(handle, LOCK_UN); ::close(handle); }
#endif
    }
};
Json read_json(const fs::path& path) {
    if (!fs::exists(path)) throw StoreError("NOT_FOUND", "Conversation was not found.");
    if (fs::file_size(path) > max_record_bytes) throw StoreError("STORE_CORRUPT", "Saved history is oversized.");
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw StoreError("STORE_IO", "Cannot read local history.");
    Json result;
    try { stream >> result; } catch (...) { throw StoreError("STORE_CORRUPT", "Saved history is damaged."); }
    if (!result.is_object()) throw StoreError("STORE_CORRUPT", "Saved history is damaged.");
    return result;
}
void replace_file(const fs::path& source, const fs::path& target) {
#ifdef _WIN32
    if (!MoveFileExW(source.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        throw StoreError("STORE_IO", "Cannot commit local history.");
#else
    fs::rename(source, target);
    const int directory = ::open(target.parent_path().c_str(), O_RDONLY);
    if (directory >= 0) { ::fsync(directory); ::close(directory); }
#endif
}
void atomic_json(const fs::path& path, const Json& value, bool keep_backup) {
    fs::path temporary = path; temporary += ".tmp";
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        const std::string text = value.dump();
        stream.write(text.data(), static_cast<std::streamsize>(text.size())); stream.flush();
        if (!stream) throw StoreError("STORE_IO", "Cannot write local history. Check available disk space.");
    }
#ifdef _WIN32
    HANDLE handle = CreateFileW(temporary.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) throw StoreError("STORE_IO", "Cannot flush local history.");
    const bool flushed = FlushFileBuffers(handle) != 0; CloseHandle(handle);
    if (!flushed) throw StoreError("STORE_IO", "Cannot flush local history.");
#else
    const int handle = ::open(temporary.c_str(), O_RDONLY);
    if (handle < 0) throw StoreError("STORE_IO", "Cannot flush local history.");
    const bool flushed = ::fsync(handle) == 0; ::close(handle);
    if (!flushed) throw StoreError("STORE_IO", "Cannot flush local history.");
#endif
    if (keep_backup && fs::exists(path)) {
        const auto previous = read_json(path); // Never rotate a corrupt primary over the valid backup.
        fs::path backup = path; backup += ".bak";
        atomic_json(backup, previous, false);
    }
    replace_file(temporary, path);
}
Json checked_record(const fs::path& path, const std::string& id) {
    Json record = read_json(path);
    try {
        auto display = validate_record(record, id);
        if (!record.contains("revision") || !record["revision"].is_number_integer() || record["revision"].get<long long>() < 1)
            throw StoreError("STORE_CORRUPT", "Saved history has an invalid revision.");
        display["revision"] = record["revision"];
        record = std::move(display);
    } catch (const StoreError& error) {
        if (error.code == "UNSUPPORTED_SCHEMA") throw;
        throw StoreError("STORE_CORRUPT", "Saved history record is damaged.");
    } catch (...) { throw StoreError("STORE_CORRUPT", "Saved history record is damaged."); }
    return record;
}
Json load_record(const fs::path& path, bool& recovered) {
    recovered = false;
    const auto id = path.stem().u8string();
    try { return checked_record(path, id); }
    catch (const StoreError& error) {
        fs::path backup = path; backup += ".bak";
        if (error.code != "STORE_CORRUPT" || !fs::exists(backup)) throw;
        recovered = true; return checked_record(backup, id);
    }
}
Json summary(const Json& record) {
    Json item = Json::object();
    for (const auto* key : {"conversation_id", "title", "kind", "created_at", "updated_at", "last_opened_at", "summary", "revision"})
        if (record.contains(key)) item[key] = record[key];
    return item;
}
struct Worker {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::function<void()>> tasks;
    bool stopping = false;
    std::thread thread;
    Worker() : thread([this] {
        for (;;) {
            std::function<void()> work;
            { std::unique_lock<std::mutex> lock(mutex); ready.wait(lock, [this] { return stopping || !tasks.empty(); });
              if (tasks.empty() && stopping) break; work = std::move(tasks.front()); tasks.pop_front(); }
            try { work(); } catch (...) {} // One consumer must not kill pending durable writes.
        }
    }) {}
    ~Worker() { { std::lock_guard<std::mutex> lock(mutex); stopping = true; } ready.notify_all(); thread.join(); }
    void push(std::function<void()> task) { { std::lock_guard<std::mutex> lock(mutex); tasks.push_back(std::move(task)); } ready.notify_one(); }
};
} // namespace
std::string AIConversationStore::scope_key(const std::string& region, const std::string& user, const std::string& environment) {
    return digest(Json::array({region, user, environment}).dump());
}
void AIConversationStore::submit(const std::string& root, const std::string& scope, const std::string& instance, Json request, Completion completion) {
    static Worker worker;
    worker.push([root, scope, instance, request = std::move(request), completion = std::move(completion)] {
        completion(execute(root, scope, instance, request));
    });
}
AIConversationStore::Json AIConversationStore::execute(const std::string& root, const std::string& scope, const std::string& instance, const Json& request) {
    Json response = {{"request_id", request.value("request_id", std::string())}, {"scope_key", scope}, {"ok", false}};
    try {
        if (!valid_id(scope) || !valid_id(instance)) throw StoreError("INVALID_SCOPE", "Invalid history scope.");
        const std::string action = string_field(request, "action", 32);
        if (action != "list" && string_field(request, "scope_key", 160) != scope) throw StoreError("SCOPE_CHANGED", "The active account or service environment changed.");
        const fs::path directory = fs::u8path(root) / scope;
        fs::create_directories(directory);
        ScopeLock lock(directory / "store.lock");
        const fs::path active_path = directory / ("active_" + digest(instance) + ".state");
        auto items = [&] {
            Json list = Json::array();
            for (const auto& entry : fs::directory_iterator(directory)) {
                if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
                const auto id = entry.path().stem().u8string();
                if (!valid_id(id) || fs::exists(directory / (id + ".deleted"))) continue;
                bool recovered = false;
                try { const auto record = load_record(entry.path(), recovered); auto item = summary(record); item["recovered_from_backup"] = recovered; list.push_back(item); }
                catch (const StoreError&) { list.push_back({{"conversation_id", id}, {"title", ""}, {"kind", "chat"}, {"unreadable", true}}); }
            }
            return list;
        };
        Json result;
        if (action == "list") {
            std::string active;
            const auto last_path = directory / "active_last.state";
            // A damaged convenience cursor must never hide otherwise readable conversations.
            auto read_active = [](const fs::path& pointer) {
                try { return read_json(pointer).value("conversation_id", std::string()); }
                catch (const std::exception&) { return std::string(); }
            };
            if (fs::exists(active_path)) active = read_active(active_path);
            if (active.empty() && fs::exists(last_path)) active = read_active(last_path);
            if (!valid_id(active) || fs::exists(directory / (active + ".deleted")) || !fs::exists(directory / (active + ".json"))) active.clear();
            result = {{"items", items()}, {"active_conversation_id", active}, {"capability_version", 1}};
        } else {
            const std::string id = string_field(request, "conversation_id", 160);
            if (!valid_id(id)) throw StoreError("INVALID_ID", "Invalid conversation identity.");
            const fs::path path = directory / (id + ".json");
            const fs::path deleted = directory / (id + ".deleted");
            if (fs::exists(deleted) && action != "delete") throw StoreError("DELETED", "This conversation has been deleted.");
            if (action == "load") {
                bool recovered; auto record = load_record(path, recovered);
                result = {{"record", record}, {"recovered_from_backup", recovered}};
            } else if (action == "create" || action == "save") {
                Json record = validate_record(request.at("record"), id);
                if (action == "create") {
                    if (fs::exists(path)) throw StoreError("ALREADY_EXISTS", "Conversation already exists.");
                    record["revision"] = 1;
                } else {
                    const Json previous = checked_record(path, id);
                    if (!request.contains("expected_revision") || !request["expected_revision"].is_number_integer() || request["expected_revision"] != previous.at("revision"))
                        throw StoreError("REVISION_CONFLICT", "Conversation changed in another window. Reload before saving.");
                    record["created_at"] = previous.value("created_at", std::string());
                    record["revision"] = previous.at("revision").get<unsigned long long>() + 1;
                }
                atomic_json(path, record, action == "save");
                result = {{"record", record}};
            } else if (action == "delete") {
                if (!fs::exists(deleted)) {
                    if (!fs::exists(path)) throw StoreError("NOT_FOUND", "Conversation was not found.");
                    try {
                        const auto previous = checked_record(path, id);
                        if (!request.contains("expected_revision") || !request["expected_revision"].is_number_integer() || request["expected_revision"] != previous.at("revision"))
                            throw StoreError("REVISION_CONFLICT", "Conversation changed in another window. Reload before deleting.");
                    } catch (const StoreError& error) {
                        if ((error.code != "STORE_CORRUPT" && error.code != "UNSUPPORTED_SCHEMA") || !request.value("corrupt", false)) throw;
                    }
                }
                atomic_json(deleted, {{"conversation_id", id}, {"deleted", true}}, false);
                for (const auto* suffix : {".json", ".json.bak", ".json.tmp", ".json.bak.tmp"}) {
                    std::error_code error; fs::remove(directory / (id + suffix), error);
                    if (error) throw StoreError("STORE_IO", "Conversation hidden, but some local files could not be removed. Retry cleanup.");
                }
                result = {{"deleted", true}};
            } else if (action == "activate") {
                bool recovered; load_record(path, recovered);
                atomic_json(active_path, {{"conversation_id", id}}, false);
                atomic_json(directory / "active_last.state", {{"conversation_id", id}}, false);
                result = {{"active_conversation_id", id}};
            } else throw StoreError("INVALID_ACTION", "Unsupported history action.");
        }
        response["ok"] = true; response["result"] = result;
    } catch (const StoreError& error) { response["error"] = {{"code", error.code}, {"message", error.what()}}; }
      catch (const std::exception&) { response["error"] = {{"code", "STORE_IO"}, {"message", "Unable to access local conversation history."}}; }
    return response;
}
} }
