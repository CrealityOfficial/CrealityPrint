#ifndef slic3r_Format_STEP_FUNC_DEF_hpp_
#define slic3r_Format_STEP_FUNC_DEF_hpp_

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace Slic3r {
// Forward declarations here to avoid (#include <Windows.h> in the Model.hpp file), which cause the compile problem.
typedef std::function<void(int load_stage, int current, int total, bool& cancel)> ImportStepProgressFn;
typedef std::function<void(bool isUtf8)> StepIsUtf8Fn;

class Model;

struct StepImportTreeNode
{
    size_t                   id{0};
    size_t                   parent_id{0};
    std::vector<size_t>      children;
    std::string              name;
    std::string              shape_type;
    std::string              object_name;
    std::string              object_key;
    int                      model_object_idx{-1};
    std::vector<int>         model_volume_indices;
    std::vector<std::string> part_guids;
    bool                     is_reference{false};
    bool                     has_shape{false};
    int                      component_count{0};
};

void append_step_import_tree_to_assembly(Model& model,
                                         const std::vector<StepImportTreeNode>& nodes,
                                         const std::vector<size_t>& loaded_object_indices);

}; // namespace Slic3r

#endif /* slic3r_Format_STEP_FUNC_DEF_hpp_ */
