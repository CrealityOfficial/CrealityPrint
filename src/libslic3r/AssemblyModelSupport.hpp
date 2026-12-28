#ifndef slic3r_AssemblyModelSupport_hpp_
#define slic3r_AssemblyModelSupport_hpp_

#include <cstddef>

namespace Slic3r {

class Model;
class ModelObject;

// Initialize a newly pasted Prepare object in the assembly as a distinct part.
void place_prepare_copy_in_assembly(Model& model, ModelObject& copy);

// Move newly imported objects beside the existing assembly as a single group.
void place_appended_assembly(Model& model, std::size_t first_new_object);

struct AssemblyModelSyncResult
{
    bool structure_changed{false};
    bool mesh_changed{false};
    bool scale_changed{false};
    bool render_state_changed{false};
    bool printable_changed{false};
    bool name_changed{false};

    bool changed() const
    {
        return structure_changed || mesh_changed || scale_changed || render_state_changed ||
               printable_changed || name_changed;
    }

    bool invalidates_undo_baseline() const
    {
        return structure_changed || mesh_changed || scale_changed;
    }
};

// Reconcile prepare-authoritative part state into the persistent independent
// assembly model while preserving assembly-authored grouping and poses.
AssemblyModelSyncResult sync_assembly_model_from_prepare(Model& assembly_model, Model& prepare_model);

// Synchronize filament and MMU painting by part GUID. prepare_to_assembly is
// used on view entry; the reverse direction is used only while leaving/saving
// from the assembly context.
bool sync_assembly_render_state(Model& assembly_model, Model& prepare_model, bool prepare_to_assembly);

} // namespace Slic3r

#endif
