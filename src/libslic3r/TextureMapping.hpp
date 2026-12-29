#ifndef slic3r_TextureMapping_hpp_
#define slic3r_TextureMapping_hpp_

#include "libslic3r.h"
#include "ColorSolver.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {

class ConfigOptionResolver;
class Model;
class ModelConfig;
class ModelVolume;
class PrintObject;
class ExtrusionEntityCollection;
class TextureMappingManager;

// Actual generated object roles and explicit binding define its Zone dependencies.
// Incomplete objects, invalid bindings and unresolved runtime references fail closed.
std::optional<std::vector<uint64_t>> texture_mapping_used_zone_ids(
    const PrintObject &object, const TextureMappingManager &manager);

inline constexpr int         kTextureMappingSchema = 1;
inline constexpr const char *kTextureMappingObjectBindingKey =
    "texture_mapping_zone_uid";

enum class TextureMappingGlobalSettingsLoadState : uint8_t {
    Empty,
    Ready,
    RecoveredMalformed,
    RecoveredUnsupportedSchema,
    RecoveredUnknownKeys
};

struct TextureMappingGlobalSettingsLoadResult {
    TextureMappingGlobalSettingsLoadState state { TextureMappingGlobalSettingsLoadState::Empty };
    std::vector<std::string>               diagnostics;

    bool recovered_to_defaults() const noexcept
    {
        return state != TextureMappingGlobalSettingsLoadState::Empty &&
               state != TextureMappingGlobalSettingsLoadState::Ready;
    }
};

// Project-owned display settings are deliberately separate from zone
// definitions: changing them must never alter runtime IDs or invalidate slicing.
// The unused preview fields retain ImageMap schema compatibility for later
// renderer work while Preview Result Colors is the only current GUI consumer.
struct TextureMappingGlobalSettings {
    static constexpr float kDefaultPreviewOpacityPct = 100.f;
    static constexpr bool  kDefaultPreviewSimulateColors = false;
    static constexpr bool  kDefaultPreviewLimitResolution = true;
    static constexpr bool  kDefaultPreviewSimulateTopSurfaceLod = true;

    float preview_opacity_pct { kDefaultPreviewOpacityPct };
    bool  preview_simulate_colors { kDefaultPreviewSimulateColors };
    std::vector<uint64_t> preview_simulate_color_zone_ids;
    bool  preview_limit_resolution { kDefaultPreviewLimitResolution };
    bool  preview_simulate_top_surface_lod { kDefaultPreviewSimulateTopSurfaceLod };

    TextureMappingGlobalSettingsLoadResult load(const std::string &serialized);
    std::string serialize() const;

    bool preview_simulate_colors_for(uint64_t stable_id) const noexcept
    {
        if (preview_simulate_colors)
            return true;
        for (uint64_t candidate : preview_simulate_color_zone_ids)
            if (candidate == stable_id)
                return true;
        return false;
    }

    bool operator==(const TextureMappingGlobalSettings &rhs) const noexcept
    {
        return preview_opacity_pct == rhs.preview_opacity_pct &&
               preview_simulate_colors == rhs.preview_simulate_colors &&
               preview_simulate_color_zone_ids == rhs.preview_simulate_color_zone_ids &&
               preview_limit_resolution == rhs.preview_limit_resolution &&
               preview_simulate_top_surface_lod == rhs.preview_simulate_top_surface_lod;
    }
    bool operator!=(const TextureMappingGlobalSettings &rhs) const noexcept
    {
        return !(*this == rhs);
    }
};

struct TextureMappingIdContext {
    size_t num_physical { 0 };
    size_t mixed_virtual_count { 0 };

    // Private inner-wall helpers keep real runtime slots but do not consume
    // paintable IDs when they follow the public mixed rows. Unknown contexts
    // conservatively treat every mixed slot as public.
    std::optional<size_t> mixed_public_span;

    size_t effective_public_mixed_span() const noexcept
    {
        return mixed_public_span.value_or(mixed_virtual_count);
    }

    bool operator==(const TextureMappingIdContext &rhs) const noexcept
    {
        return num_physical == rhs.num_physical &&
               mixed_virtual_count == rhs.mixed_virtual_count &&
               effective_public_mixed_span() == rhs.effective_public_mixed_span();
    }
    bool operator!=(const TextureMappingIdContext &rhs) const noexcept { return !(*this == rhs); }
};

enum class TextureMappingLayoutState : uint8_t {
    Ready,
    ArithmeticOverflow,
    ChannelLimitExceeded,
    DocumentProtected
};

struct TextureMappingLayout {
    TextureMappingLayoutState state { TextureMappingLayoutState::Ready };
    TextureMappingIdContext   id_context;
    size_t                    texture_zone_count { 0 };
    std::optional<size_t>     total_runtime_channels { size_t(0) };
    std::string               diagnostic;

    bool executable() const noexcept { return state == TextureMappingLayoutState::Ready; }
    std::optional<unsigned int> zone_id_for_index(size_t zone_index) const noexcept;
};

TextureMappingLayout checked_texture_mapping_layout(const TextureMappingIdContext &id_context,
                                                     size_t                         texture_zone_count);

// Mapped-object identity is project state, independent from user-owned process
// settings such as wall_filament. The stable zone ID survives runtime filament
// layout changes and is serialized with the ModelObject config.
std::optional<uint64_t> texture_mapping_object_binding_stable_id(
    const ModelConfig &object_config) noexcept;
bool set_texture_mapping_object_binding(
    ModelConfig &object_config, std::optional<uint64_t> stable_id);

// Upgrade the old object/model-part wall override representation in-place.
// Returns the number of ModelObjects migrated.
size_t migrate_legacy_texture_mapping_object_bindings(
    Model &model, const TextureMappingManager &manager);

// Once any body region on an object layer uses sidewall ImageMap, every body
// collection on that object layer must use the same physical component. A
// target without texture_physical_tool_0based participates in routing but not
// in consensus; this is how ordinary physical regions join a mapped layer
// without changing the no-Texture path. FullSpectrum body paths are an explicit
// conflict because silently repainting them would destroy their semantics.
enum class TextureMappingObjectLayerToolRoutingState : uint8_t {
    Unmapped,
    Applied,
    InvalidTarget,
    InvalidPhysicalTool,
    ConflictingPhysicalTools,
    ConflictingFullSpectrumBody
};

struct TextureMappingObjectLayerToolRoutingTarget {
    ExtrusionEntityCollection *perimeters { nullptr };
    ExtrusionEntityCollection *thin_fills { nullptr };
    ExtrusionEntityCollection *fills { nullptr };
    std::optional<int>          texture_physical_tool_0based;
    bool                        contains_full_spectrum_body { false };
};

struct TextureMappingObjectLayerToolRoutingResult {
    TextureMappingObjectLayerToolRoutingState state {
        TextureMappingObjectLayerToolRoutingState::Unmapped
    };
    int    physical_tool_0based { -1 };
    int    problem_tool_0based { -1 };
    size_t source_target_index { size_t(-1) };
    size_t problem_target_index { size_t(-1) };

    bool ok() const noexcept
    {
        return state == TextureMappingObjectLayerToolRoutingState::Unmapped ||
               state == TextureMappingObjectLayerToolRoutingState::Applied;
    }
};

TextureMappingObjectLayerToolRoutingResult apply_texture_mapping_object_layer_tools(
    const std::vector<TextureMappingObjectLayerToolRoutingTarget> &body_regions,
    size_t                                                         num_physical) noexcept;

// Convenience wrapper for a single mapped region. Validation still happens
// transactionally before any root or nested collection is changed.
bool apply_texture_mapping_object_layer_tool(
    ExtrusionEntityCollection &perimeters,
    ExtrusionEntityCollection &thin_fills,
    ExtrusionEntityCollection &fills,
    int                        physical_tool_0based,
    size_t                     num_physical) noexcept;

enum class TextureMappingDefinitionState : uint8_t {
    Ready,
    BrokenDefinition
};

struct TextureMappingSolverOptions {
    ColorMetric          color_metric { ColorMetric::OklabSoftCap4Dark4 };
    MixModel             mix_model { MixModel::PigmentPainter };
    ColorLookupMode      lookup_mode { ColorLookupMode::ClosestMix };
    bool                 dithering_enabled { false };
    ColorDitheringMethod dithering_method { ColorDitheringMethod::OrderedBayer };
};

enum class TextureMappingModulationMode : uint8_t {
    LineWidth,
    PerimeterPathV2
};

struct TextureMappingProcessParameters {
    double maximum_outer_width_mm;
    double minimum_outer_width_mm;
    double strength_percent;
};

// Reuse the original process keys. Sparse object values override mode defaults
// without writing automatic defaults back into the object's saved config.
TextureMappingProcessParameters texture_mapping_process_parameters(
    const ConfigOptionResolver &process, TextureMappingModulationMode mode,
    const ConfigOptionResolver *object_overrides = nullptr);

enum class TextureMappingTDCalibrationMode : uint8_t {
    None,
    Absolute,
    Neighbor
};

struct TextureMappingSidewallOptions {
    static constexpr float kMinSamplingResolutionMm = 0.04f;
    static constexpr float kMaxSamplingResolutionMm = 10.f;
    static constexpr float kDefaultSamplingResolutionMm = 0.16f;
    static constexpr float kMinMaximumInsetMm = 0.01f;
    static constexpr float kMaxMaximumInsetMm = 0.35f;
    static constexpr float kDefaultMaximumInsetMm = 0.35f;
    static constexpr float kDefaultMinimumVisibilityPct = 30.f;
    static constexpr float kDefaultFilamentOverhangContrastPct = 100.f;
    static constexpr float kMinToneGamma = 0.5f;
    static constexpr float kMaxToneGamma = 3.f;
    static constexpr float kDefaultToneGamma = 1.f;
    static constexpr float kMinTransmissionDistanceMm = 0.01f;
    static constexpr float kMaxTransmissionDistanceMm = 50.f;

    TextureMappingModulationMode modulation_mode { TextureMappingModulationMode::LineWidth };
    TextureMappingTDCalibrationMode td_calibration_mode { TextureMappingTDCalibrationMode::Absolute };

    float sampling_resolution_mm { kDefaultSamplingResolutionMm };
    float maximum_inset_mm { kDefaultMaximumInsetMm };
    // Color simulation only; these settings never change sliced wall geometry.
    bool  minimum_visibility_enabled { true };
    float minimum_visibility_pct { kDefaultMinimumVisibilityPct };
    float filament_overhang_contrast_pct { kDefaultFilamentOverhangContrastPct };
    float tone_gamma { kDefaultToneGamma };

    // These vectors follow component_ids order, never physical-array indexing.
    // Empty means the documented safe default (maximum inset / 100% / 0%).
    std::vector<float> component_surface_offsets_mm;
    std::vector<float> component_angles_deg;
    std::vector<float> component_strength_pct;
    std::vector<float> component_minimum_offset_pct;
    // Empty means every selected component has an uncalibrated TD of zero.
    // A non-empty vector must exactly follow component_ids order and length.
    std::vector<float> component_transmission_distances_mm;

    bool high_resolution_sampling { true };
    bool protect_seams { true };
    bool protect_small_perimeters { true };
    bool protect_top_visible_walls { true };
    bool smooth_width_transitions { true };
    bool clip_rebuilt_geometry { true };
    bool fallback_to_original_geometry { true };

    std::vector<float> effective_component_surface_offsets_mm(size_t component_count) const;
    std::vector<float> effective_component_angles_deg(size_t component_count) const;
    float component_strength_factor(size_t component_index) const noexcept;
    float component_minimum_offset_factor(size_t component_index) const noexcept;
};

// Explicit extension seams. They intentionally carry no executable fields in
// the sidewall milestone, so future additions must update the schema allowlist.
struct TextureMappingMappingOptions {};
struct TextureMappingContoningOptions {};

struct TextureMappingZone {
    uint64_t                  stable_id { 0 };
    std::string               name;
    bool                      enabled { true };
    std::vector<unsigned int> component_ids;
    TextureMappingSolverOptions   solver_options;
    TextureMappingMappingOptions  mapping_options;
    TextureMappingSidewallOptions sidewall_options;
    TextureMappingContoningOptions contoning_options;

    // Runtime-only fields. zone_id_1based is never serialized and exists for
    // disabled/broken slots too, but only when the complete layout is safe.
    std::optional<unsigned int>       zone_id_1based;
    TextureMappingDefinitionState    definition_state { TextureMappingDefinitionState::Ready };
    std::vector<std::string>          definition_diagnostics;

    bool definition_executable() const noexcept
    {
        return definition_state == TextureMappingDefinitionState::Ready;
    }
    bool ready_for_assignment() const noexcept { return definition_executable() && enabled; }
};

struct TextureMappingZoneValidation {
    bool                     executable { false };
    bool                     repaired { false };
    std::vector<std::string> diagnostics;
};

// Performs ordered de-duplication, physical-range validation, and safe numeric
// clamping. Broken zones keep their slot and are disabled, matching load rules.
TextureMappingZoneValidation validate_texture_mapping_zone(TextureMappingZone &zone,
                                                            size_t              num_physical);

enum class TextureMappingDocumentState : uint8_t {
    Empty,
    Ready,
    ReadOnlyMalformed,
    ReadOnlyUnsupportedSchema,
    ReadOnlyUnknownKeys
};

struct TextureMappingLoadResult {
    TextureMappingDocumentState state { TextureMappingDocumentState::Empty };
    std::vector<std::string>     diagnostics;

    bool supported() const noexcept
    {
        return state == TextureMappingDocumentState::Empty ||
               state == TextureMappingDocumentState::Ready;
    }
    bool read_only() const noexcept { return !supported(); }
};

class TextureMappingManager
{
public:
    TextureMappingManager();

    TextureMappingLoadResult load_definitions(const std::string             &serialized,
                                               const TextureMappingIdContext &id_context);

    // Protected documents return the exact original bytes. Supported empty
    // managers use the configuration contract's empty-string representation.
    std::string serialize_definitions() const;

    // Includes the complete runtime namespace and only the referenced zones'
    // canonical definitions. Missing, unavailable or unready dependencies have
    // no safe signature. The input order and duplicate stable IDs are ignored.
    std::optional<std::string> slicing_dependency_signature(
        const std::vector<uint64_t> &used_zone_stable_ids) const;

    // Explicit reset is the only operation that discards protected raw data.
    void reset(const TextureMappingIdContext &id_context = {});

    bool rebuild_layout(const TextureMappingIdContext &id_context);

    // Rewrites physical component references after one physical filament slot
    // is removed. The deleted component follows a valid physical replacement;
    // otherwise it is removed from the component list. If no selected component
    // remains, the first remaining physical slot is selected with default
    // calibration. replacement_filament_index is expressed in the old,
    // zero-based runtime namespace and is accepted only for physical IDs.
    bool remap_deleted_physical_filament(unsigned int deleted_physical_id_1based,
                                         int          replacement_filament_index,
                                         const TextureMappingIdContext &new_id_context);

    bool try_replace_zones(std::vector<TextureMappingZone> zones,
                           const TextureMappingIdContext  &id_context,
                           std::string                    *error = nullptr);

    const std::vector<TextureMappingZone> &zones() const noexcept { return m_zones; }
    size_t zone_count() const noexcept { return m_zones.size(); }

    const TextureMappingZone *zone_from_stable_id(uint64_t stable_id) const noexcept;
    const TextureMappingZone *zone_from_runtime_id(unsigned int runtime_id_1based) const noexcept;
    std::optional<unsigned int> runtime_id_for_stable_id(uint64_t stable_id) const noexcept;
    std::optional<unsigned int> resolve_zone_component(unsigned int runtime_id_1based,
                                                       int          layer_index) const noexcept;

    const TextureMappingLayout &layout() const noexcept { return m_layout; }
    bool has_layout_for(const TextureMappingIdContext &id_context) const noexcept
    {
        return m_layout.executable() && m_layout.id_context == id_context;
    }
    bool executable_layout() const noexcept { return m_layout.executable(); }

    TextureMappingDocumentState document_state() const noexcept { return m_document_state; }
    bool read_only_protected() const noexcept
    {
        return m_document_state != TextureMappingDocumentState::Empty &&
               m_document_state != TextureMappingDocumentState::Ready;
    }
    bool editable() const noexcept { return !read_only_protected(); }

    // Persistence must retain every currently allocated runtime slot. A missing
    // value means the document/layout is protected and references must remain
    // untouched because their future schema cannot be interpreted safely.
    std::optional<size_t> persisted_reference_channel_limit() const noexcept
    {
        if (!m_layout.executable())
            return std::nullopt;
        return m_layout.total_runtime_channels;
    }

    const std::string &preserved_raw_definitions() const noexcept { return m_preserved_raw_definitions; }
    const std::vector<std::string> &diagnostics() const noexcept { return m_diagnostics; }

private:
    uint64_t allocate_stable_id();
    void normalize_stable_ids(std::vector<std::string> &diagnostics);
    void clear_runtime_ids() noexcept;

    std::vector<TextureMappingZone> m_zones;
    uint64_t                        m_next_stable_id { 1 };
    TextureMappingDocumentState     m_document_state { TextureMappingDocumentState::Empty };
    std::string                     m_preserved_raw_definitions;
    std::vector<std::string>        m_diagnostics;
    TextureMappingLayout            m_layout;
};

// Collect before changing the model's runtime filament assignments. Only
// model-part volumes whose effective wall references a removed stable zone
// and whose ImageTexture was generated by projection are returned. Ordinary
// imported textures, facet/vertex colors, RawAtlas data and MMU paint remain
// untouched. The caller owns the model and keeps it alive until clearing.
// Protected or unavailable manager layouts are not interpreted.
std::vector<ModelVolume *> collect_removed_texture_mapping_projections(
    Model &model, const TextureMappingManager &old_manager,
    const TextureMappingManager &new_manager);

// Remove stable object bindings whose zone was deleted. Call after taking the
// undo snapshot and before publishing the new manager.
size_t clear_removed_texture_mapping_object_bindings(
    Model &model, const TextureMappingManager &new_manager);

// Call after the transaction's undo snapshot and before publishing/remapping
// the new namespace. Rechecks projection provenance and touches changed color
// sources, invalidating preview/slicing caches. Returns volumes actually cleared.
size_t clear_texture_mapping_projected_images(const std::vector<ModelVolume *> &volumes);

} // namespace Slic3r

#endif /* slic3r_TextureMapping_hpp_ */
