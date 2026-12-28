#include "AssemblyModelSupport.hpp"

#include "Model.hpp"
#include "ModelInstance.hpp"
#include "ModelObject.hpp"
#include "ModelVolume.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>

namespace Slic3r {

bool sync_assembly_render_state(Model& assembly_model, Model& prepare_model, bool prepare_to_assembly)
{
    std::unordered_map<std::string, ModelVolume*> prepare_by_guid;
    for (ModelObject* object : prepare_model.objects)
        for (ModelVolume* volume : object->volumes)
            if (volume != nullptr && volume->is_model_part() && !volume->part_guid().empty())
                prepare_by_guid.emplace(volume->part_guid(), volume);

    bool changed = false;
    for (ModelObject* assembly_object : assembly_model.objects) {
        for (ModelVolume* assembly_volume : assembly_object->volumes) {
            if (assembly_volume == nullptr || assembly_volume->assembly_src_guid().empty())
                continue;
            auto source_it = prepare_by_guid.find(assembly_volume->assembly_src_guid());
            if (source_it == prepare_by_guid.end())
                continue;

            ModelVolume* prepare_volume = source_it->second;
            ModelVolume* source = prepare_to_assembly ? prepare_volume : assembly_volume;
            ModelVolume* target = prepare_to_assembly ? assembly_volume : prepare_volume;
            const int source_extruder = source->extruder_id();

            if (!prepare_to_assembly) {
                ModelObject* target_object = target->get_object();
                int model_part_count = 0;
                if (target_object != nullptr) {
                    for (const ModelVolume* volume : target_object->volumes)
                        if (volume != nullptr && volume->is_model_part() && ++model_part_count > 1)
                            break;
                }
                if (target_object != nullptr && model_part_count == 1) {
                    const ConfigOptionInt* object_extruder =
                        dynamic_cast<const ConfigOptionInt*>(target_object->config.option("extruder"));
                    const int resolved_object_extruder =
                        (object_extruder == nullptr || object_extruder->getInt() == 0) ? 1 : object_extruder->getInt();
                    if (resolved_object_extruder != source_extruder || target->config.has("extruder")) {
                        target_object->config.set_key_value("extruder", new ConfigOptionInt(source_extruder));
                        target->config.erase("extruder");
                        changed = true;
                    }
                } else if (target->extruder_id() != source_extruder) {
                    target->config.set_key_value("extruder", new ConfigOptionInt(source_extruder));
                    changed = true;
                }
            } else if (target->extruder_id() != source_extruder) {
                target->config.set_key_value("extruder", new ConfigOptionInt(source_extruder));
                changed = true;
            }

            if (source->mmu_segmentation_facets.get_data() != target->mmu_segmentation_facets.get_data()) {
                target->mmu_segmentation_facets.assign(source->mmu_segmentation_facets);
                changed = true;
            }
        }
    }
    return changed;
}

AssemblyModelSyncResult sync_assembly_model_from_prepare(Model& assembly_model, Model& prepare_model)
{
    AssemblyModelSyncResult result;

    struct PreparePart {
        ModelObject* object;
        ModelVolume* volume;
    };
    std::unordered_map<std::string, PreparePart> prepare_by_guid;
    for (ModelObject* object : prepare_model.objects) {
        if (object == nullptr)
            continue;
        for (ModelVolume* volume : object->volumes) {
            if (volume == nullptr || !volume->is_model_part())
                continue;
            const std::string& guid = volume->ensure_part_guid();
            prepare_by_guid.emplace(guid, PreparePart{object, volume});
        }
    }

    result.render_state_changed = sync_assembly_render_state(assembly_model, prepare_model, true);

    std::unordered_map<std::string, ModelObject*> assembly_object_by_guid;
    for (ModelObject* object : assembly_model.objects)
        for (ModelVolume* volume : object->volumes)
            if (volume != nullptr && !volume->assembly_src_guid().empty())
                assembly_object_by_guid.emplace(volume->assembly_src_guid(), object);

    for (ModelObject* prepare_object : prepare_model.objects) {
        if (prepare_object == nullptr)
            continue;
        ModelObject* mapped_object = nullptr;
        for (ModelVolume* prepare_volume : prepare_object->volumes) {
            if (prepare_volume == nullptr || !prepare_volume->is_model_part())
                continue;
            auto mapped_it = assembly_object_by_guid.find(prepare_volume->part_guid());
            if (mapped_it != assembly_object_by_guid.end()) {
                mapped_object = mapped_it->second;
                break;
            }
        }

        if (mapped_object == nullptr) {
            const bool has_model_part = std::any_of(prepare_object->volumes.begin(), prepare_object->volumes.end(),
                [](const ModelVolume* volume) { return volume != nullptr && volume->is_model_part(); });
            if (!has_model_part)
                continue;
            mapped_object = assembly_model.add_object(*prepare_object);
            for (ModelVolume* volume : mapped_object->volumes) {
                if (volume == nullptr || !volume->is_model_part())
                    continue;
                volume->set_assembly_src_guid(volume->ensure_part_guid());
                assembly_object_by_guid.emplace(volume->assembly_src_guid(), mapped_object);
            }
            result.structure_changed = true;
            continue;
        }

        for (ModelVolume* prepare_volume : prepare_object->volumes) {
            if (prepare_volume == nullptr || !prepare_volume->is_model_part() ||
                assembly_object_by_guid.count(prepare_volume->part_guid()) != 0)
                continue;
            ModelVolume* added = mapped_object->add_volume(*prepare_volume);
            added->set_assembly_src_guid(prepare_volume->part_guid());
            assembly_object_by_guid.emplace(prepare_volume->part_guid(), mapped_object);
            result.structure_changed = true;
        }
    }

    for (int object_idx = int(assembly_model.objects.size()) - 1; object_idx >= 0; --object_idx) {
        ModelObject* object = assembly_model.objects[object_idx];
        for (int volume_idx = int(object->volumes.size()) - 1; volume_idx >= 0; --volume_idx) {
            ModelVolume* volume = object->volumes[volume_idx];
            const std::string& source_guid = volume->assembly_src_guid();
            if (!source_guid.empty() && prepare_by_guid.count(source_guid) == 0) {
                object->delete_volume(size_t(volume_idx));
                result.structure_changed = true;
            }
        }
        if (object->volumes.empty()) {
            assembly_model.delete_object(size_t(object_idx));
            result.structure_changed = true;
        }
    }

    struct ScaleUpdate {
        ModelObject* assembly_object;
        ModelVolume* assembly_volume;
        ModelObject* prepare_object;
        Vec3d target;
        double uniform_ratio;
    };
    std::vector<ScaleUpdate> scale_updates;

    for (ModelObject* assembly_object : assembly_model.objects) {
        bool object_mesh_changed = false;
        const Vec3d assembly_instance_scale = assembly_object->instances.empty() ? Vec3d::Ones() :
            assembly_object->instances.front()->get_assemble_transformation().get_scaling_factor();
        for (ModelVolume* assembly_volume : assembly_object->volumes) {
            if (assembly_volume == nullptr || assembly_volume->assembly_src_guid().empty())
                continue;
            auto prepare_it = prepare_by_guid.find(assembly_volume->assembly_src_guid());
            if (prepare_it == prepare_by_guid.end())
                continue;
            ModelObject* prepare_object = prepare_it->second.object;
            ModelVolume* prepare_volume = prepare_it->second.volume;

            if (assembly_volume->name != prepare_volume->name) {
                assembly_volume->name = prepare_volume->name;
                result.name_changed = true;
            }

            if (assembly_volume->get_mesh_shared_ptr().get() != prepare_volume->get_mesh_shared_ptr().get()) {
                std::shared_ptr<const TriangleMesh> mesh = prepare_volume->get_mesh_shared_ptr();
                assembly_volume->set_mesh(mesh);
                assembly_volume->set_convex_hull_shared_ptr(prepare_volume->get_convex_hull_shared_ptr());
                assembly_volume->set_new_unique_id();
                object_mesh_changed = true;
                result.mesh_changed = true;
            }

            const Vec3d prepare_instance_scale = prepare_object->instances.empty() ? Vec3d::Ones() :
                prepare_object->instances.front()->get_scaling_factor();
            const Vec3d target_scale = prepare_instance_scale
                .cwiseProduct(prepare_volume->get_transformation().get_scaling_factor())
                .cwiseQuotient(assembly_instance_scale);
            const Vec3d current_scale = assembly_volume->get_assemble_transformation().get_scaling_factor();
            if ((current_scale - target_scale).cwiseAbs().maxCoeff() > 1e-6) {
                double uniform_ratio = 0.0;
                if (current_scale.cwiseAbs().minCoeff() > 1e-9) {
                    const Vec3d ratios = target_scale.cwiseQuotient(current_scale);
                    if (ratios.maxCoeff() - ratios.minCoeff() <= 1e-6)
                        uniform_ratio = ratios.x();
                }
                scale_updates.push_back({assembly_object, assembly_volume, prepare_object, target_scale, uniform_ratio});
            }

            const bool prepare_printable = prepare_object->printable &&
                std::all_of(prepare_object->instances.begin(), prepare_object->instances.end(),
                            [](const ModelInstance* instance) { return instance == nullptr || instance->printable; });
            if (assembly_volume->printable() != prepare_printable) {
                assembly_volume->set_printable(prepare_printable);
                result.printable_changed = true;
            }
        }
        if (object_mesh_changed)
            assembly_object->invalidate_bounding_box();
        assembly_object->printable = true;
        for (ModelInstance* instance : assembly_object->instances)
            if (instance != nullptr)
                instance->printable = true;
    }

    std::unordered_map<ModelObject*, std::vector<size_t>> updates_by_prepare_object;
    for (size_t i = 0; i < scale_updates.size(); ++i)
        updates_by_prepare_object[scale_updates[i].prepare_object].push_back(i);

    std::map<ModelObject*, std::pair<double, Vec3d>> instance_rescales;
    std::map<std::pair<int, int>, double> volume_offset_ratios;
    std::map<std::pair<int, int>, Vec3d> new_volume_scales;

    auto assembly_indices = [&](ModelObject* object, ModelVolume* volume) {
        const int object_idx = int(std::find(assembly_model.objects.begin(), assembly_model.objects.end(), object) - assembly_model.objects.begin());
        const int volume_idx = int(std::find(object->volumes.begin(), object->volumes.end(), volume) - object->volumes.begin());
        return std::make_pair(object_idx, volume_idx);
    };

    for (const auto& group : updates_by_prepare_object) {
        double ratio = 0.0;
        bool uniform = true;
        BoundingBoxf3 box;
        std::set<ModelObject*> group_objects;
        for (size_t update_idx : group.second) {
            const ScaleUpdate& update = scale_updates[update_idx];
            if (update.uniform_ratio <= 0.0 ||
                (ratio != 0.0 && std::abs(ratio - update.uniform_ratio) > 1e-6)) {
                uniform = false;
                break;
            }
            ratio = update.uniform_ratio;
            group_objects.insert(update.assembly_object);
            if (!update.assembly_object->instances.empty()) {
                const Transform3d world = update.assembly_object->instances.front()->get_assemble_transformation().get_matrix() *
                                          update.assembly_volume->get_assemble_transformation().get_matrix();
                box.merge(update.assembly_volume->mesh().bounding_box().transformed(world));
            }
        }
        if (!uniform || ratio <= 0.0 || std::abs(ratio - 1.0) <= 1e-6 || !box.defined)
            continue;
        const Vec3d pivot(box.center().x(), box.center().y(), box.min.z());
        for (ModelObject* object : group_objects)
            instance_rescales.emplace(object, std::make_pair(ratio, pivot));
        for (size_t update_idx : group.second)
            volume_offset_ratios.emplace(assembly_indices(scale_updates[update_idx].assembly_object,
                                                          scale_updates[update_idx].assembly_volume), ratio);
    }

    for (const ScaleUpdate& update : scale_updates) {
        Geometry::Transformation transform = update.assembly_volume->get_assemble_transformation();
        const auto key = assembly_indices(update.assembly_object, update.assembly_volume);
        auto ratio_it = volume_offset_ratios.find(key);
        if (ratio_it != volume_offset_ratios.end())
            transform.set_offset(transform.get_offset() * ratio_it->second);
        transform.set_scaling_factor(update.target);
        update.assembly_volume->set_assemble_transformation(transform);
        update.assembly_object->invalidate_bounding_box();
        new_volume_scales.emplace(key, update.target);
        result.scale_changed = true;
    }

    for (const auto& rescale : instance_rescales) {
        ModelObject* object = rescale.first;
        const double ratio = rescale.second.first;
        const Vec3d& pivot = rescale.second.second;
        for (ModelInstance* instance : object->instances) {
            Geometry::Transformation transform = instance->get_assemble_transformation();
            transform.set_offset(pivot + ratio * (transform.get_offset() - pivot));
            instance->set_assemble_transformation(transform);
        }
        object->invalidate_bounding_box();
    }

    AssemblyStepsTreeData& steps = assembly_model.get_assembly_steps_tree_data();
    if (!steps.nodes.empty() && result.scale_changed) {
        std::function<void(int)> update_node = [&](int node_idx) {
            if (node_idx < 0 || node_idx >= int(steps.nodes.size()))
                return;
            AssemblyStepsTreeNode& node = steps.nodes[node_idx];
            for (auto& entry : node.kf_data.entries) {
                bool touched = false;
                for (auto& object_transform : entry.data.object_transformations) {
                    if (object_transform.first < 0 || object_transform.first >= int(assembly_model.objects.size()))
                        continue;
                    ModelObject* object = assembly_model.objects[object_transform.first];
                    auto rescale_it = instance_rescales.find(object);
                    if (rescale_it == instance_rescales.end())
                        continue;
                    const double ratio = rescale_it->second.first;
                    const Vec3d& pivot = rescale_it->second.second;
                    object_transform.second.set_offset(pivot + ratio * (object_transform.second.get_offset() - pivot));
                    touched = true;
                }
                for (auto& volume_transform : entry.data.volume_transformations) {
                    auto scale_it = new_volume_scales.find(volume_transform.first);
                    if (scale_it == new_volume_scales.end())
                        continue;
                    volume_transform.second.set_scaling_factor(scale_it->second);
                    auto ratio_it = volume_offset_ratios.find(volume_transform.first);
                    if (ratio_it != volume_offset_ratios.end())
                        volume_transform.second.set_offset(volume_transform.second.get_offset() * ratio_it->second);
                    touched = true;
                }
                if (touched)
                    entry.need_save = true;
            }
            for (int child : node.children)
                update_node(child);
        };
        for (int root : steps.roots)
            update_node(root);
    }

    return result;
}

} // namespace Slic3r
