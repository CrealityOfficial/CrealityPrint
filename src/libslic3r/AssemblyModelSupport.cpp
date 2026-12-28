#include "Model.hpp"
#include "ModelObject.hpp"
#include "ModelVolume.hpp"

#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <algorithm>
#include <map>

namespace Slic3r {

const std::string& ModelVolume::ensure_part_guid(bool force) const
{
    if (m_part_guid.empty() || force)
        m_part_guid = boost::uuids::to_string(boost::uuids::random_generator()());
    return m_part_guid;
}

void append_step_import_tree_to_assembly(Model& model,
                                         const std::vector<StepImportTreeNode>& nodes,
                                         const std::vector<size_t>& loaded_object_indices)
{
    if (nodes.empty() || loaded_object_indices.empty())
        return;

    AssemblyTreeData& tree = model.get_assembly_tree_data();
    long long uid_offset = 0;
    for (const AssemblyTreeNodeData& existing : tree.nodes) {
        if (existing.uid.rfind("step:", 0) != 0)
            continue;
        try {
            uid_offset = std::max(uid_offset, std::stoll(existing.uid.substr(5)));
        } catch (const std::exception&) {
        }
    }

    std::map<size_t, int> local_to_tree_idx;
    for (const StepImportTreeNode& imported : nodes) {
        int object_idx = -1;
        if (imported.model_object_idx >= 0 &&
            size_t(imported.model_object_idx) < loaded_object_indices.size() &&
            loaded_object_indices[imported.model_object_idx] < model.objects.size()) {
            object_idx = int(loaded_object_indices[imported.model_object_idx]);
        }

        ModelObject *object = object_idx >= 0 ? model.objects[object_idx] : nullptr;
        std::vector<int> volume_indices;
        if (object != nullptr) {
            for (size_t i = 0; i < imported.model_volume_indices.size(); ++i) {
                int volume_idx = imported.model_volume_indices[i];
                const std::string expected_guid = i < imported.part_guids.size() ? imported.part_guids[i] : std::string();
                if (!expected_guid.empty() &&
                    (volume_idx < 0 || volume_idx >= int(object->volumes.size()) ||
                     object->volumes[volume_idx]->part_guid() != expected_guid)) {
                    volume_idx = -1;
                    for (int candidate_idx = 0; candidate_idx < int(object->volumes.size()); ++candidate_idx) {
                        if (object->volumes[candidate_idx] != nullptr &&
                            object->volumes[candidate_idx]->part_guid() == expected_guid) {
                            volume_idx = candidate_idx;
                            break;
                        }
                    }
                }
                if (volume_idx >= 0 && volume_idx < int(object->volumes.size()) &&
                    std::find(volume_indices.begin(), volume_indices.end(), volume_idx) == volume_indices.end()) {
                    volume_indices.push_back(volume_idx);
                }
            }
            if (volume_indices.empty() && imported.has_shape && imported.component_count == 0 &&
                object->volumes.size() == 1) {
                volume_indices.push_back(0);
            }
        }

        int parent_tree_idx = -1;
        if (imported.parent_id != 0) {
            auto parent = local_to_tree_idx.find(imported.parent_id);
            if (parent != local_to_tree_idx.end())
                parent_tree_idx = parent->second;
        }

        const bool is_leaf = imported.has_shape && imported.component_count == 0;
        AssemblyTreeNodeData tree_node;
        tree_node.id = int(tree.nodes.size());
        tree_node.parent_id = parent_tree_idx;
        tree_node.object_idx = object_idx;
        tree_node.volume_idx = volume_indices.size() == 1 ? volume_indices.front() : -1;
        tree_node.selectable = object != nullptr && (!is_leaf || !volume_indices.empty());
        tree_node.uid = "step:" + std::to_string(uid_offset + static_cast<long long>(imported.id));
        tree_node.label = imported.name.empty() ? "Unnamed" : imported.name;

        const int tree_idx = int(tree.nodes.size());
        tree.nodes.emplace_back(std::move(tree_node));
        tree.checked_node_indices.push_back(tree.nodes.back().id);
        if (parent_tree_idx >= 0)
            tree.nodes[parent_tree_idx].children.push_back(tree_idx);
        else
            tree.roots.push_back(tree_idx);
        local_to_tree_idx[imported.id] = tree_idx;

        if (object != nullptr && volume_indices.size() > 1) {
            tree.nodes[tree_idx].selectable = false;
            for (int volume_idx : volume_indices) {
                ModelVolume *volume = object->volumes[volume_idx];
                AssemblyTreeNodeData volume_node;
                volume_node.id = int(tree.nodes.size());
                volume_node.parent_id = tree_idx;
                volume_node.object_idx = object_idx;
                volume_node.volume_idx = volume_idx;
                volume_node.selectable = true;
                volume_node.uid = tree.nodes[tree_idx].uid + ":part:" + volume->ensure_part_guid();
                volume_node.label = volume->name.empty() ? "Volume " + std::to_string(volume_idx + 1) : volume->name;
                const int volume_tree_idx = int(tree.nodes.size());
                tree.nodes.emplace_back(std::move(volume_node));
                tree.nodes[tree_idx].children.push_back(volume_tree_idx);
                tree.checked_node_indices.push_back(tree.nodes.back().id);
            }
        }
    }

    model.set_assembly_tree_json_str(tree.to_json_string());
}

} // namespace Slic3r
