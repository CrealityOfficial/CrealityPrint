#include "AssemblyTreeJson.hpp"

#include "nlohmann/json.hpp"

#include <cmath>
#include <string>
#include <utility>

namespace Slic3r {

using nlohmann::json;

namespace {
constexpr size_t MaxAssemblyJsonBytes      = 64u * 1024u * 1024u;
constexpr size_t MaxAssemblyTreeNodes      = 100000u;
constexpr size_t MaxAssemblyTreeReferences = 500000u;
}

static bool validate_tree_document_version(const json &root, std::string *error)
{
    if (error != nullptr)
        error->clear();
    if (!root.is_object()) {
        if (error != nullptr)
            *error = "assembly tree root must be an object";
        return false;
    }
    const auto version_it = root.find("version");
    if (version_it == root.end())
        return true; // Legacy pre-version document: schema 1.
    if (!version_it->is_number()) {
        if (error != nullptr)
            *error = "assembly tree version must be numeric";
        return false;
    }
    const double version = version_it->get<double>();
    if (!std::isfinite(version) || std::abs(version - 1.0) > 1e-9) {
        if (error != nullptr)
            *error = std::string("unsupported assembly tree version ") + std::to_string(version) +
                     " (supported 1.0)";
        return false;
    }
    return true;
}

static json node_to_json(const AssemblyTreeNodeData& node)
{
    return json{
        {"id", node.id},
        {"parent_id", node.parent_id},
        {"object_idx", node.object_idx},
        {"volume_idx", node.volume_idx},
        {"selectable", node.selectable},
        {"uid", node.uid},
        {"label", node.label},
        {"children", node.children}
    };
}
bool                        AssemblyTreeData::show_origin_step_tree = false;
static AssemblyTreeNodeData node_from_json(const json &j)
{
    AssemblyTreeNodeData node;
    node.id         = j.value("id", -1);
    node.parent_id  = j.value("parent_id", -1);
    node.object_idx = j.value("object_idx", -1);
    node.volume_idx = j.value("volume_idx", -1);
    node.selectable = j.value("selectable", true);
    node.uid        = j.value("uid", std::string());
    node.label      = j.value("label", std::string());
    node.children   = j.value("children", std::vector<int>());
    return node;
}

std::string AssemblyTreeData::to_json_string() const
{
    json j;
    j["version"] = 1;//V1.0 2020610
    j["roots"]   = this->roots;
    j["checked_node_indices"] = this->checked_node_indices;
    j["nodes"]   = json::array();
    for (const AssemblyTreeNodeData& node : this->nodes)
        j["nodes"].push_back(node_to_json(node));
    return j.dump();
}

bool AssemblyTreeData::from_json_string(const std::string& json_string, AssemblyTreeData& tree, std::string* error)
{
    if (json_string.size() > MaxAssemblyJsonBytes) {
        if (error != nullptr)
            *error = "assembly tree JSON exceeds the 64 MiB safety limit";
        return false;
    }
    try {
        json j = json::parse(json_string);
        if (!validate_tree_document_version(j, error))
            return false;
        if (!j.contains("nodes") || !j["nodes"].is_array()) {
            if (error != nullptr)
                *error = "assembly tree nodes must be an array";
            return false;
        }
        const auto &nodes_json = j["nodes"];
        if (nodes_json.size() > MaxAssemblyTreeNodes) {
            if (error != nullptr)
                *error = "assembly tree contains too many nodes";
            return false;
        }

        size_t reference_count = 0;
        const auto count_references = [&](const json &value) -> bool {
            if (!value.is_array() || value.size() > MaxAssemblyTreeReferences - reference_count)
                return false;
            reference_count += value.size();
            return true;
        };
        const auto roots_it = j.find("roots");
        if (roots_it != j.end() && !count_references(*roots_it)) {
            if (error != nullptr)
                *error = "assembly tree contains too many node references";
            return false;
        }
        const auto checked_it = j.find("checked_node_indices");
        if (checked_it != j.end() && !count_references(*checked_it)) {
            if (error != nullptr)
                *error = "assembly tree contains too many node references";
            return false;
        }
        for (const json &node_json : nodes_json) {
            if (!node_json.is_object()) {
                if (error != nullptr)
                    *error = "assembly tree node must be an object";
                return false;
            }
            const auto children_it = node_json.find("children");
            if (children_it != node_json.end() && !count_references(*children_it)) {
                if (error != nullptr)
                    *error = "assembly tree contains too many node references";
                return false;
            }
        }
        AssemblyTreeData parsed;
        parsed.roots = j.value("roots", std::vector<int>());
        const auto checked_node_indices_it = j.find("checked_node_indices");
        if (checked_node_indices_it != j.end())
            parsed.checked_node_indices = checked_node_indices_it->get<std::vector<int>>();
        if (auto nodes_it = j.find("nodes"); nodes_it != j.end() && nodes_it->is_array()) {
            parsed.nodes.reserve(nodes_it->size());
            for (const json& node_json : *nodes_it)
                parsed.nodes.emplace_back(node_from_json(node_json));
        }
        if (checked_node_indices_it == j.end()) {
            parsed.checked_node_indices.reserve(parsed.nodes.size());
            for (size_t node_idx = 0; node_idx < parsed.nodes.size(); ++node_idx)
                parsed.checked_node_indices.emplace_back(parsed.nodes[node_idx].id >= 0 ? parsed.nodes[node_idx].id : static_cast<int>(node_idx));
        }
        tree = std::move(parsed);
        return true;
    } catch (const std::exception& e) {
        if (error != nullptr)
            *error = e.what();
        return false;
    }
}

} // namespace Slic3r
