#ifndef slic3r_AIConversationStore_hpp_
#define slic3r_AIConversationStore_hpp_
#include "nlohmann/json.hpp"
#include <functional>
#include <string>
namespace Slic3r { namespace GUI {
// AI-only local data. No project, model, configuration or printer restoration.
class AIConversationStore {
public:
    using Json = nlohmann::json;
    using Completion = std::function<void(Json)>;
    static std::string scope_key(const std::string& region, const std::string& user, const std::string& environment);
    static void submit(const std::string& root, const std::string& scope, const std::string& instance,
                       Json request, Completion completion);
    // Synchronous boundary for the serialized worker and focused storage tests.
    static Json execute(const std::string& root, const std::string& scope, const std::string& instance, const Json& request);
};
} }
#endif
