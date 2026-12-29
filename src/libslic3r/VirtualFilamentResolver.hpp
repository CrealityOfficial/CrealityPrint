#ifndef slic3r_VirtualFilamentResolver_hpp_
#define slic3r_VirtualFilamentResolver_hpp_

#include "TextureMapping.hpp"

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {

class DynamicPrintConfig;
class MixedFilamentManager;
class ModelObject;

enum class VirtualFilamentKind : uint8_t {
    NoAssignment,
    Physical,
    FullSpectrum,
    TextureMappingZone,
    Invalid
};

enum class VirtualFilamentStatus : uint8_t {
    NotApplicable,
    Ready,
    Disabled,
    BrokenDefinition
};

struct ResolvedVirtualFilament {
    VirtualFilamentKind           kind { VirtualFilamentKind::Invalid };
    VirtualFilamentStatus         status { VirtualFilamentStatus::NotApplicable };
    unsigned int                  runtime_id_1based { 0 };
    std::optional<uint64_t>       stable_id;
    std::vector<unsigned int>     potential_physical_ids_1based;
};

struct PhysicalFilamentCandidateResolution {
    std::vector<unsigned int> physical_ids_1based;
    std::vector<unsigned int> unresolved_runtime_ids_1based;

    bool complete() const noexcept { return unresolved_runtime_ids_1based.empty(); }
};

// This is the only adapter from the existing FullSpectrum manager into the
// Texture Mapping ID layout. The manager supplies both the complete runtime
// slot count and the public span that must fit the paintable-ID limit.
TextureMappingIdContext texture_mapping_id_context(
    size_t                      num_physical,
    const MixedFilamentManager &mixed_filament_manager) noexcept;

// Body runtime IDs shared by slicing and Prepare inventory. An object-bound
// Mapping palette owns body tools; generic assignments and paint stay targets.
// Callers filter instances/plates and add independent support/custom tools.
std::vector<unsigned int> collect_object_body_runtime_filaments(
    const ModelObject           &object,
    const DynamicPrintConfig    &global_config,
    const TextureMappingManager &texture_mapping_manager);

// Resolve runtime filament IDs to the highest physical component ID needed for
// sizing physical per-filament arrays. Unknown or unavailable virtual IDs never
// contribute their runtime number.
unsigned int max_used_physical_filament_id(
    const std::vector<unsigned int> &runtime_ids_1based,
    size_t                           num_physical,
    const MixedFilamentManager     &mixed_filament_manager,
    const TextureMappingManager    &texture_mapping_manager);

// Expand N + M + T runtime IDs into conservative physical candidates. The
// configuration overload reconstructs the same FullSpectrum/Texture namespace
// used by Print::apply, so non-GUI consumers never index physical arrays with
// virtual IDs. Invalid definitions are reported instead of clamped to tool 1.
PhysicalFilamentCandidateResolution resolve_runtime_filament_candidates(
    const std::vector<unsigned int> &runtime_ids_1based,
    size_t                           num_physical,
    const MixedFilamentManager     &mixed_filament_manager,
    const TextureMappingManager    &texture_mapping_manager);

PhysicalFilamentCandidateResolution resolve_runtime_filament_candidates(
    const std::vector<unsigned int> &runtime_ids_1based,
    const DynamicPrintConfig        &config);

// Build a complete old-runtime-ID -> new-runtime-ID map for a Texture zone
// edit. Physical and FullSpectrum slots remain identity-mapped; Texture slots
// follow stable IDs, and a removed zone maps to zero. nullopt means that an
// atomic, identity-safe remap cannot be constructed.
std::optional<std::vector<unsigned int>> build_texture_mapping_runtime_id_remap(
    const TextureMappingIdContext &id_context,
    const TextureMappingManager   &old_manager,
    const TextureMappingManager   &new_manager);

// Apply an old-runtime-ID remap to each distinct target address exactly once.
// GUI views may expose the same edited configuration through multiple owners;
// applying a non-idempotent old->new remap twice would corrupt surviving IDs.
template<typename Target, typename Visitor>
bool visit_unique_runtime_remap_targets(std::initializer_list<Target *> candidates,
                                        Visitor                         visitor)
{
    std::vector<Target *> visited;
    visited.reserve(candidates.size());
    bool changed = false;
    for (Target *candidate : candidates) {
        if (candidate == nullptr ||
            std::find(visited.begin(), visited.end(), candidate) != visited.end())
            continue;
        visited.emplace_back(candidate);
        if (visitor(*candidate))
            changed = true;
    }
    return changed;
}

class VirtualFilamentResolver
{
public:
    VirtualFilamentResolver(size_t                       num_physical,
                            const MixedFilamentManager  &mixed_filament_manager,
                            const TextureMappingManager &texture_mapping_manager);

    ResolvedVirtualFilament resolve(unsigned int runtime_id_1based) const;

    // Resolve every runtime-ID family and expose the complete conservative
    // physical component set. The ordinary resolve() path deliberately keeps
    // FullSpectrum opaque; physical-only consumers should use this method
    // instead of interpreting IDs above num_physical themselves.
    ResolvedVirtualFilament resolve_with_physical_candidates(
        unsigned int runtime_id_1based) const;

    bool ready() const noexcept { return m_ready; }
    const std::string &diagnostic() const noexcept { return m_diagnostic; }
    const TextureMappingIdContext &id_context() const noexcept { return m_id_context; }
    const TextureMappingLayout &layout() const noexcept { return m_layout; }

private:
    const MixedFilamentManager  &m_mixed_filament_manager;
    const TextureMappingManager &m_texture_mapping_manager;
    TextureMappingIdContext      m_id_context;
    TextureMappingLayout         m_layout;
    bool                         m_ready { false };
    std::string                  m_diagnostic;
};

} // namespace Slic3r

#endif /* slic3r_VirtualFilamentResolver_hpp_ */
