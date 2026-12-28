#include <glad/gl.h>

#include "3DScene.hpp"
#include "GLShader.hpp"
#include "GLTexture.hpp"
#include "GUI_App.hpp"
#include "GUI_Colors.hpp"
#include "Plater.hpp"
#include "BitmapCache.hpp"
#include "Camera.hpp"
#include "SurfaceColorPreviewLimits.hpp"
#include "SurfaceTexturePreview.hpp"
#include "libslic3r/ImageProjectionCore.hpp"
#include "SurfaceColorPreviewConfig.hpp"
#include "Jobs/BoostThreadWorker.hpp"
#include "GpuSurfacePaint/Rendering/SceneOverlayRenderer.hpp"
#include "GpuSurfacePaint/Rendering/SceneAnnotationVerificationPolicy.hpp"
#include "GLCanvas3D.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#ifdef _WIN32
#include <psapi.h>
#endif
#include <chrono>

#include "libslic3r/BuildVolume.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/SLAPrint.hpp"
#include "libslic3r/Slicing.hpp"
#include "libslic3r/Format/STL.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/VirtualFilamentResolver.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Tesselate.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/SurfaceColorData.hpp"
#include "libslic3r/ColorSolver.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/TextureMappingOffset.hpp"
#include "libslic3r/TextureMappingTargetColor.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/QuadricEdgeCollapse.hpp"
#include "slic3r/GUI/PartPlate.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <mutex>
#include <thread>
#include <tuple>

#include <boost/log/trivial.hpp>

#include <boost/filesystem/operations.hpp>
#include <boost/algorithm/string/predicate.hpp>

#include <Eigen/Dense>

#ifdef HAS_GLSAFE
void glAssertRecentCallImpl(const char* file_name, unsigned int line, const char* function_name)
{
#if defined(NDEBUG)
    // In release mode, only show OpenGL errors if sufficiently high loglevel.
    if (Slic3r::get_logging_level() < 5)
        return;
#endif // NDEBUG

    GLenum err = glGetError();
    if (err == GL_NO_ERROR)
        return;
    const char* sErr = 0;
    switch (err) {
    case GL_INVALID_ENUM:       sErr = "Invalid Enum";      break;
    case GL_INVALID_VALUE:      sErr = "Invalid Value";     break;
    // be aware that GL_INVALID_OPERATION is generated if glGetError is executed between the execution of glBegin and the corresponding execution of glEnd
    case GL_INVALID_OPERATION:  sErr = "Invalid Operation"; break;
    case GL_STACK_OVERFLOW:     sErr = "Stack Overflow";    break;
    case GL_STACK_UNDERFLOW:    sErr = "Stack Underflow";   break;
    case GL_OUT_OF_MEMORY:      sErr = "Out Of Memory";     break;
    default:                    sErr = "Unknown";           break;
    }
    BOOST_LOG_TRIVIAL(error) << "OpenGL error in " << file_name << ":" << line << ", function " << function_name << "() : " << (int)err << " - " << sErr;
//    assert(false);
}
#endif // HAS_GLSAFE

// BBS
std::vector<Slic3r::ColorRGBA> get_extruders_colors()
{
    unsigned char                     rgba_color[4] = {};
    std::vector<std::string>          colors        = Slic3r::GUI::wxGetApp().plater()->get_extruder_colors_from_plater_config();
    std::vector<Slic3r::ColorRGBA> colors_out(colors.size());
    for (const std::string &color : colors) {
        Slic3r::GUI::BitmapCache::parse_color4(color, rgba_color);
        size_t color_idx      = &color - &colors.front();
        colors_out[color_idx] = {
            float(rgba_color[0]) / 255.f,
            float(rgba_color[1]) / 255.f,
            float(rgba_color[2]) / 255.f,
            float(rgba_color[3]) / 255.f,
        };
    }
    return colors_out;
}

float FullyTransparentMaterialThreshold  = 0.1f;
float FullTransparentModdifiedToFixAlpha = 0.3f;
float FULL_BLACK_THRESHOLD = 0.18f;

Slic3r::ColorRGBA adjust_color_for_rendering(const Slic3r::ColorRGBA &colors)
{
    if (colors.a() < FullyTransparentMaterialThreshold) { // completely transparent
        return {1, 1, 1, FullTransparentModdifiedToFixAlpha};
    }
    else if(colors.r() < FULL_BLACK_THRESHOLD && colors.g() < FULL_BLACK_THRESHOLD && colors.b() < FULL_BLACK_THRESHOLD) { // black
        return {FULL_BLACK_THRESHOLD, FULL_BLACK_THRESHOLD, FULL_BLACK_THRESHOLD, colors.a()};
    }
    else
        return colors;
}

namespace Slic3r {

struct SurfaceColorPreviewBuildState
{
    enum class Status : uint8_t { Building, Ready, Failed, Consumed };

    std::atomic<Status>                   status{Status::Building};
    std::mutex                            geometry_mutex;
    std::shared_ptr<const TriangleMesh>   source_mesh;
    std::optional<GUI::GLModel::Geometry> geometry;
};

// CPU-only derived pixels. Publication is guarded by status release/acquire;
// readers never move the raster, so multiple instances may share one result.
struct SurfaceTexturePreviewColorState
{
    enum class Status : uint8_t { Building, Ready, Failed, Canceled };
    std::atomic<Status>                  status { Status::Building };
    std::shared_ptr<const RgbaRaster>    image;
};

struct SurfaceTexturePreviewLayoutState
{
    enum class Status : uint8_t { Building, Ready, Failed, Canceled };
    std::atomic<Status> status { Status::Building };
    std::shared_ptr<const TriangleMesh> mesh;
    std::shared_ptr<const ImageTextureData> texture;
};

namespace { thread_local GpuPaintTestBodyRender* test_body_render_output = nullptr; }
using MMUSegRenderCacheKey = std::pair<const TriangleMesh*, ObjectBase::Timestamp>;
struct MMUSegRenderCacheValue
{
    std::weak_ptr<const TriangleMesh> geometry;
    std::vector<std::weak_ptr<GUI::GLModel::RenderData>> render_data;
};
using SurfaceColorPreviewRenderCacheKey =
    std::tuple<const TriangleMesh*, ObjectBase::Timestamp, uint64_t>;
using SurfaceColorPreviewRenderCacheValue = std::weak_ptr<GUI::GLModel::RenderData>;
using SurfaceColorPreviewBuildCacheValue = std::weak_ptr<SurfaceColorPreviewBuildState>;
using SurfaceTexturePreviewCacheKey =
    std::tuple<const TriangleMesh*, ObjectBase::Timestamp, const ImageTextureData*>;
using SurfaceTexturePreviewRenderCacheValue = std::weak_ptr<GUI::GLModel::RenderData>;
using SurfaceTexturePreviewBuildCacheValue = std::weak_ptr<SurfaceColorPreviewBuildState>;
using SurfaceTexturePreviewColorCacheKey =
    std::tuple<const TriangleMesh*, ObjectBase::Timestamp, const ImageTextureData*, uint64_t>;
using SurfaceTexturePreviewColorBuildCacheValue = std::weak_ptr<SurfaceTexturePreviewColorState>;
using SurfaceTexturePreviewTextureCacheValue = std::weak_ptr<GUI::GLTexture>;

static std::map<MMUSegRenderCacheKey, MMUSegRenderCacheValue> s_mmuseg_render_cache;
static std::map<SurfaceColorPreviewRenderCacheKey, SurfaceColorPreviewRenderCacheValue> s_surface_color_preview_render_cache;
static std::map<SurfaceColorPreviewRenderCacheKey, SurfaceColorPreviewBuildCacheValue> s_surface_color_preview_build_cache;
static std::map<SurfaceTexturePreviewCacheKey, SurfaceTexturePreviewRenderCacheValue> s_surface_texture_preview_render_cache;
static std::map<SurfaceTexturePreviewCacheKey, SurfaceTexturePreviewBuildCacheValue> s_surface_texture_preview_build_cache;
static std::map<SurfaceTexturePreviewColorCacheKey, SurfaceTexturePreviewColorBuildCacheValue> s_surface_texture_preview_color_build_cache;
static std::map<SurfaceTexturePreviewColorCacheKey, SurfaceTexturePreviewTextureCacheValue> s_surface_texture_preview_texture_cache;
using RawAtlasPreviewKey = std::pair<const RawAtlasInput *, ObjectBase::Timestamp>;
static std::map<RawAtlasPreviewKey, std::weak_ptr<const ImageTextureData>> s_raw_atlas_preview_cache;

namespace {
std::shared_ptr<const ImageTextureData> raw_atlas_preview_texture(
    const RawAtlasInput &raw, ObjectBase::Timestamp timestamp)
{
    for (auto it = s_raw_atlas_preview_cache.begin(); it != s_raw_atlas_preview_cache.end();) {
        if (it->second.expired())
            it = s_raw_atlas_preview_cache.erase(it);
        else
            ++it;
    }
    const RawAtlasPreviewKey key{&raw, timestamp};
    const auto found = s_raw_atlas_preview_cache.find(key);
    if (found != s_raw_atlas_preview_cache.end())
        if (auto cached = found->second.lock())
            return cached;
    if (!raw.valid() || raw.channels < 2 || raw.channels > 4)
        return nullptr;

    auto texture = std::make_shared<ImageTextureData>();
    texture->image.width = raw.width;
    texture->image.height = raw.height;
    texture->image.alpha_mode = RgbaRasterAlphaMode::Straight;
    texture->image.pixels_rgba.resize(size_t(raw.width) * raw.height * 4);
    for (size_t pixel = 0; pixel < size_t(raw.width) * raw.height; ++pixel) {
        const size_t source = pixel * raw.channels;
        const size_t target = pixel * 4;
        texture->image.pixels_rgba[target] = raw.bytes[source];
        texture->image.pixels_rgba[target + 1] = raw.bytes[source + 1];
        texture->image.pixels_rgba[target + 2] = raw.channels > 2 ? raw.bytes[source + 2] : raw.bytes[source];
        texture->image.pixels_rgba[target + 3] = raw.mask.empty() ? 255 : raw.mask[pixel];
    }
    texture->triangle_uvs = raw.triangle_uvs;
    texture->sampling.uv_origin = SurfaceUvOrigin::TopLeft;
    if (!texture->valid())
        return nullptr;
    s_raw_atlas_preview_cache[key] = texture;
    return texture;
}

constexpr float    kSurfaceColorPreviewOffset = 0.001f;
constexpr uint32_t kSurfaceColorPreviewMaxSubdivisionDepth = 9;
constexpr size_t   kSurfaceColorPreviewMaxConcurrentBuilds = 2;

class SurfaceColorPreviewWorkerPool
{
public:
    SurfaceColorPreviewWorkerPool()
    {
        for (std::unique_ptr<GUI::BoostThreadWorker> &worker : m_workers) {
            worker = std::make_unique<GUI::BoostThreadWorker>(
                std::shared_ptr<ProgressIndicator>{}, "surface_color_preview");
        }
    }

    void process_events()
    {
        for (const std::unique_ptr<GUI::BoostThreadWorker> &worker : m_workers)
            worker->process_events();
    }

    bool has_idle_worker()
    {
        process_events();
        return std::any_of(m_workers.begin(), m_workers.end(),
            [](const std::unique_ptr<GUI::BoostThreadWorker> &worker) {
                return worker->is_idle();
            });
    }

    template<class ProcessFn>
    bool submit(ProcessFn process)
    {
        process_events();
        for (const std::unique_ptr<GUI::BoostThreadWorker> &worker : m_workers) {
            if (!worker->is_idle())
                continue;
            return GUI::queue_job(
                *worker, std::move(process),
                [](bool, std::exception_ptr &error) { error = nullptr; });
        }
        return false;
    }

private:
    std::array<std::unique_ptr<GUI::BoostThreadWorker>,
               kSurfaceColorPreviewMaxConcurrentBuilds> m_workers;
};

SurfaceColorPreviewWorkerPool& surface_color_preview_worker_pool()
{
    static SurfaceColorPreviewWorkerPool pool;
    return pool;
}

void process_surface_color_preview_worker_events() noexcept
{
    try {
        surface_color_preview_worker_pool().process_events();
    } catch (...) {
        // Initialization can be retried when the next preview build is
        // submitted. Submitted jobs consume their own exceptions.
    }
}

void schedule_surface_color_preview_poll()
{
    // This helper is called only from render_surface_color_preview(), hence
    // all wx and canvas access stays on the render/UI thread.
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return;
    GUI::GLCanvas3D* canvas = plater->get_current_canvas3D();
    if (canvas != nullptr)
        canvas->schedule_extra_frame(100);
}

void surface_color_preview_signature_mix(uint64_t &seed, uint64_t value)
{
    seed ^= value + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2);
}

void surface_color_preview_signature_mix(uint64_t &seed, const std::string &value)
{
    for (unsigned char byte : value)
        surface_color_preview_signature_mix(seed, uint64_t(byte));
    surface_color_preview_signature_mix(seed, uint64_t(value.size()));
}

void surface_color_preview_signature_mix(uint64_t &seed, float value)
{
    static_assert(sizeof(float) == sizeof(uint32_t), "preview signature requires 32-bit float");
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    surface_color_preview_signature_mix(seed, uint64_t(bits));
}

void surface_color_preview_signature_mix(uint64_t &seed, double value)
{
    static_assert(sizeof(double) == sizeof(uint64_t), "preview signature requires 64-bit double");
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    surface_color_preview_signature_mix(seed, bits);
}

void surface_color_preview_signature_mix(uint64_t &seed, const std::vector<float> &values)
{
    surface_color_preview_signature_mix(seed, uint64_t(values.size()));
    for (float value : values)
        surface_color_preview_signature_mix(seed, value);
}

SurfaceColorPreviewSpecification surface_color_preview_specification(
    const ModelObject &model_object,
    const ModelVolume &model_volume)
{
    SurfaceColorPreviewSpecification result;
    if (GUI::wxGetApp().preset_bundle == nullptr ||
        !has_texture_mapping_projection(model_object))
        return result;

    const PresetBundle& bundle = *GUI::wxGetApp().preset_bundle;
    const VirtualFilamentResolver resolver(bundle.filament_presets.size(),
                                           bundle.mixed_filaments,
                                           bundle.texture_mapping);
    if (!resolver.ready())
        return result;

    // New projects bind the whole object with a stable zone ID. Keep the
    // effective wall lookup only for historical volume-only assignments.
    const TextureMappingZone *bound_zone =
        texture_mapping_object_zone(model_object, bundle.texture_mapping);
    const TextureMappingZone *zone = bound_zone;
    if (zone == nullptr) {
        const ConfigOption *wall_option =
            model_volume.config.option("wall_filament");
        if (wall_option == nullptr || wall_option->getInt() == 0)
            wall_option = model_object.config.option("wall_filament");
        const int wall_filament =
            wall_option != nullptr ? wall_option->getInt() : 0;
        if (wall_filament <= 0)
            return result;

        const ResolvedVirtualFilament resolved =
            resolver.resolve(static_cast<unsigned int>(wall_filament));
        if (resolved.kind != VirtualFilamentKind::TextureMappingZone ||
            resolved.status != VirtualFilamentStatus::Ready ||
            !resolved.stable_id)
            return result;
        zone = bundle.texture_mapping.zone_from_stable_id(
            *resolved.stable_id);
    }
    if (zone == nullptr || !zone->ready_for_assignment())
        return result;

    const SurfaceColorPreviewConfig preview_config(
        bundle.prints.get_edited_preset().config,
        bundle.filaments.default_preset().config,
        bundle.printers.get_edited_preset().config,
        bundle.project_config);
    result.ready = true;
    result.object_bound_target_colors = bound_zone != nullptr;
    result.signature = 0xcbf29ce484222325ull;
    if (result.object_bound_target_colors) {
        const auto *palette = bundle.project_config.option<ConfigOptionStrings>("filament_colour");
        if (palette == nullptr) {
            result.ready = false;
            return result;
        }
        const auto *default_wall = preview_config.option<ConfigOptionInt>("wall_filament");
        result.default_base_runtime_id = default_wall != nullptr && default_wall->value > 0 ?
            unsigned(default_wall->value) : 1u;
        result.base_target_rgb = resolve_texture_mapping_target_color(
            resolve_texture_mapping_base_runtime_id(model_object, model_volume, result.default_base_runtime_id),
            bundle.mixed_filaments, palette->values);
        if (!result.base_target_rgb) {
            result.ready = false;
            return result;
        }
        // Include underlay changes without invalidating the source image or UVs.
        surface_color_preview_signature_mix(result.signature, uint64_t(model_volume.mmu_segmentation_facets.timestamp()));
        for (float channel : *result.base_target_rgb)
            surface_color_preview_signature_mix(result.signature, channel);
        for (const std::string &color : palette->values)
            surface_color_preview_signature_mix(result.signature, color);
        for (const std::string &color : bundle.mixed_filaments.display_colors())
            surface_color_preview_signature_mix(result.signature, color);
    }
    surface_color_preview_signature_mix(result.signature, zone->stable_id);

    if (!bundle.texture_mapping_global_settings.preview_simulate_colors_for(
            zone->stable_id))
        return result;
    result.simulate_result_colors = true;
    surface_color_preview_signature_mix(result.signature, uint64_t(1));

    const ConfigOptionStrings *filament_colors =
        bundle.project_config.option<ConfigOptionStrings>("filament_colour");
    if (filament_colors == nullptr)
        return result;

    result.component_colors.reserve(zone->component_ids.size());
    for (unsigned int component_id : zone->component_ids) {
        if (component_id == 0 || component_id > filament_colors->values.size()) {
            result.component_colors.clear();
            return result;
        }
        const std::string &encoded = filament_colors->values[component_id - 1];
        ColorRGB decoded;
        if (!decode_color(encoded, decoded)) {
            result.component_colors.clear();
            return result;
        }
        result.component_colors.push_back(
            SolverColorRGB { { decoded.r(), decoded.g(), decoded.b() } });
        surface_color_preview_signature_mix(result.signature, uint64_t(component_id));
        surface_color_preview_signature_mix(result.signature, encoded);
    }

    if (result.component_colors.empty() || result.component_colors.size() > 4) {
        result.component_colors.clear();
        return result;
    }

    // One component always prints its sole physical color. No inverse solver,
    // process-width calibration or spatial dithering is needed for this preview.
    if (result.component_colors.size() == 1) {
        result.simulation_parameters_valid = true;
        return result;
    }

    result.solver_options = zone->solver_options;
    result.sidewall_options = zone->sidewall_options;

    bool bayer_origin_valid = true;
    if (result.solver_options.dithering_enabled) {
        const BoundingBoxf3 mesh_bbox = model_volume.mesh().bounding_box();
        bayer_origin_valid = mesh_bbox.defined && mesh_bbox.min.allFinite() &&
                             mesh_bbox.max.allFinite();
        if (bayer_origin_valid)
            result.bayer_origin_local_mm = mesh_bbox.min.head<2>();
    }

    // Prepare has no sliced layer schedule. Use the nominal process/printer
    // values, resolved from the same preset sources as full_fff_config(). The
    // canvas's Plater::config() intentionally omits these process options.

    configure_surface_color_preview(result, preview_config, &model_object.config.get());
    result.simulation_parameters_valid = result.simulation_parameters_valid && bayer_origin_valid;

    surface_color_preview_signature_mix(
        result.signature, uint64_t(result.simulation_parameters_valid ? 1 : 0));
    if (result.simulation_parameters_valid) {
        surface_color_preview_signature_mix(result.signature, result.base_outer_width_mm);
        surface_color_preview_signature_mix(result.signature, result.layer_height_mm);
        surface_color_preview_signature_mix(result.signature, result.global_strength);
        surface_color_preview_signature_mix(result.signature, result.maximum_outer_width_mm);
        surface_color_preview_signature_mix(result.signature, result.minimum_outer_width_mm);
    }
    surface_color_preview_signature_mix(
        result.signature, uint64_t(static_cast<uint8_t>(result.solver_options.color_metric)));
    surface_color_preview_signature_mix(
        result.signature, uint64_t(static_cast<uint8_t>(result.solver_options.mix_model)));
    surface_color_preview_signature_mix(
        result.signature, uint64_t(static_cast<uint8_t>(result.solver_options.lookup_mode)));
    surface_color_preview_signature_mix(
        result.signature, uint64_t(result.solver_options.dithering_enabled ? 1 : 0));
    if (result.solver_options.dithering_enabled && bayer_origin_valid) {
        surface_color_preview_signature_mix(result.signature, result.bayer_origin_local_mm.x());
        surface_color_preview_signature_mix(result.signature, result.bayer_origin_local_mm.y());
    }
    surface_color_preview_signature_mix(
        result.signature, uint64_t(static_cast<uint8_t>(result.solver_options.dithering_method)));
    surface_color_preview_signature_mix(
        result.signature, uint64_t(static_cast<uint8_t>(result.sidewall_options.modulation_mode)));
    surface_color_preview_signature_mix(
        result.signature, uint64_t(static_cast<uint8_t>(result.sidewall_options.td_calibration_mode)));
    surface_color_preview_signature_mix(result.signature, result.sidewall_options.sampling_resolution_mm);
    surface_color_preview_signature_mix(result.signature, result.sidewall_options.maximum_inset_mm);
    surface_color_preview_signature_mix(
        result.signature, uint64_t(result.sidewall_options.high_resolution_sampling ? 1 : 0));
    surface_color_preview_signature_mix(result.signature, result.sidewall_options.tone_gamma);
    surface_color_preview_signature_mix(
        result.signature, result.sidewall_options.filament_overhang_contrast_pct);
    surface_color_preview_signature_mix(
        result.signature, uint64_t(result.sidewall_options.minimum_visibility_enabled ? 1 : 0));
    surface_color_preview_signature_mix(
        result.signature, result.sidewall_options.minimum_visibility_pct);
    surface_color_preview_signature_mix(
        result.signature, result.sidewall_options.component_surface_offsets_mm);
    surface_color_preview_signature_mix(
        result.signature, result.sidewall_options.component_angles_deg);
    surface_color_preview_signature_mix(
        result.signature, result.sidewall_options.component_strength_pct);
    surface_color_preview_signature_mix(
        result.signature, result.sidewall_options.component_minimum_offset_pct);
    surface_color_preview_signature_mix(
        result.signature, result.sidewall_options.component_transmission_distances_mm);
    surface_color_preview_signature_mix(
        result.signature, uint64_t(result.sidewall_options.protect_seams ? 1 : 0));
    surface_color_preview_signature_mix(
        result.signature, uint64_t(result.sidewall_options.protect_small_perimeters ? 1 : 0));
    surface_color_preview_signature_mix(
        result.signature, uint64_t(result.sidewall_options.protect_top_visible_walls ? 1 : 0));
    surface_color_preview_signature_mix(
        result.signature, uint64_t(result.sidewall_options.smooth_width_transitions ? 1 : 0));
    surface_color_preview_signature_mix(
        result.signature, uint64_t(result.sidewall_options.clip_rebuilt_geometry ? 1 : 0));
    surface_color_preview_signature_mix(
        result.signature, uint64_t(result.sidewall_options.fallback_to_original_geometry ? 1 : 0));
    return result;
}

int surface_color_preview_hex_value(char value)
{
    return value >= '0' && value <= '9' ? value - '0' :
           value >= 'a' && value <= 'f' ? value - 'a' + 10 :
           value >= 'A' && value <= 'F' ? value - 'A' + 10 : -1;
}

std::shared_ptr<const TextureMappingRegionBaseSnapshot> surface_color_region_snapshot(
    const GLVolume &volume, const ModelObject &object, const ModelVolume &model_volume,
    const SurfaceColorPreviewSpecification &specification)
{
    if (!specification.object_bound_target_colors || GUI::wxGetApp().preset_bundle == nullptr) {
        volume.surface_color_preview_region_base.reset();
        volume.surface_color_preview_region_key.clear();
        return nullptr;
    }
    const PresetBundle &bundle = *GUI::wxGetApp().preset_bundle;
    const auto *palette = bundle.project_config.option<ConfigOptionStrings>("filament_colour");
    if (palette == nullptr)
        return nullptr;
    const ModelInstance *instance = volume.instance_idx() >= 0 &&
        size_t(volume.instance_idx()) < object.instances.size() ?
        object.instances[size_t(volume.instance_idx())] : nullptr;
    const std::string key = TextureMappingRegionBaseSnapshot::signature_for(
        object, model_volume, bundle.mixed_filaments, palette->values,
        specification.default_base_runtime_id, instance);
    if (volume.surface_color_preview_region_base == nullptr ||
        key != volume.surface_color_preview_region_key) {
        auto snapshot = std::make_shared<const TextureMappingRegionBaseSnapshot>(
            object, model_volume, bundle.mixed_filaments, palette->values,
            specification.default_base_runtime_id, instance);
        volume.surface_color_preview_region_base = std::move(snapshot);
        volume.surface_color_preview_region_key = key;
    }
    return volume.surface_color_preview_region_base;
}

ColorRGBA surface_color_preview_background(const RgbaFacetsData &facets)
{
    static const std::string key = R"("background_color":"#)";
    const size_t key_pos = facets.metadata_json.find(key);
    if (key_pos == std::string::npos || key_pos + key.size() + 8 > facets.metadata_json.size())
        return ColorRGBA(1.f, 1.f, 1.f, 1.f);

    const size_t rgba_pos = key_pos + key.size();
    std::array<float, 4> channels{};
    for (size_t channel = 0; channel < channels.size(); ++channel) {
        const int high = surface_color_preview_hex_value(facets.metadata_json[rgba_pos + channel * 2]);
        const int low = surface_color_preview_hex_value(facets.metadata_json[rgba_pos + channel * 2 + 1]);
        if (high < 0 || low < 0)
            return ColorRGBA(1.f, 1.f, 1.f, 1.f);
        channels[channel] = float((high << 4) | low) / 255.f;
    }
    // ImageMap treats the configured background as opaque.
    return ColorRGBA(channels[0], channels[1], channels[2], 1.f);
}

ColorRGBA composite_surface_color_preview(uint32_t rgba, const ColorRGBA &background)
{
    const float alpha = float(rgba & 0xffu) / 255.f;
    const float red = float((rgba >> 24) & 0xffu) / 255.f;
    const float green = float((rgba >> 16) & 0xffu) / 255.f;
    const float blue = float((rgba >> 8) & 0xffu) / 255.f;
    return ColorRGBA(red * alpha + background.r() * (1.f - alpha),
                     green * alpha + background.g() * (1.f - alpha),
                     blue * alpha + background.b() * (1.f - alpha),
                     1.f);
}

bool build_surface_color_preview_geometry(
    const RgbaFacetsData &facets,
    const indexed_triangle_set &mesh,
    const SurfaceColorPreviewSpecification &specification,
    GUI::GLModel::Geometry &geometry,
    const GUI::Job::Ctl &ctl)
{
    if (ctl.was_canceled() ||
        (specification.simulate_result_colors &&
         !specification.simulation_parameters_valid))
        return false;
    const size_t mapped_source_triangles = facets.triangles_to_split.size();
    if (mapped_source_triangles > mesh.indices.size())
        return false;

    // Limit extra subdivision without rejecting or dropping source facets.
    // Large meshes retain at least one preview triangle per original facet.
    const size_t preview_triangle_budget = std::max(
        mesh.indices.size(), GUI::kSurfaceColorPreviewSubdivisionTargetTriangles);
    const size_t unmapped_triangles = mesh.indices.size() - mapped_source_triangles;
    const size_t mapped_triangle_budget = preview_triangle_budget - unmapped_triangles;
    if (mapped_source_triangles > mapped_triangle_budget)
        return false;

    const RgbaFacetPreviewLodOptions lod_options{
        kSurfaceColorPreviewMaxSubdivisionDepth,
        mapped_triangle_budget
    };
    std::vector<RgbaFacetLeafTriangle> leaves;
    if ((mapped_source_triangles != 0 && !expand_rgba_facets_to_preview_triangles(facets, mesh, lod_options, leaves)) ||
        ctl.was_canceled() || (mapped_source_triangles != 0 && leaves.empty()) || leaves.size() > mapped_triangle_budget)
        return false;

    const size_t preview_triangles = leaves.size() + unmapped_triangles;
    if (preview_triangles > size_t(std::numeric_limits<GLsizei>::max()) / 3)
        return false;

    GUI::GLModel::Geometry candidate;
    candidate.format = { GUI::GLModel::Geometry::EPrimitiveType::Triangles,
                         GUI::GLModel::Geometry::EVertexLayout::P3N3C4 };
    const size_t preview_vertices = preview_triangles * 3;
    if (preview_vertices > candidate.vertices.max_size() /
            GUI::GLModel::Geometry::vertex_stride_floats(candidate.format) ||
        preview_vertices > candidate.indices.max_size())
        return false;
    candidate.reserve_vertices(preview_vertices);
    candidate.reserve_indices(preview_vertices);

    const ColorRGBA background = specification.base_target_rgb ?
        ColorRGBA((*specification.base_target_rgb)[0], (*specification.base_target_rgb)[1],
                  (*specification.base_target_rgb)[2], 1.f) : surface_color_preview_background(facets);
    SurfaceColorPreviewColorEvaluator color_evaluator(specification);
    const auto preview_color = [&color_evaluator](const ColorRGBA &target, const Vec3f &position) {
        return color_evaluator.color(target, position);
    };

    unsigned int vertex_index = 0;
    auto append_triangle = [&candidate, &vertex_index](
                               const std::array<Vec3f, 3> &vertices,
                               const ColorRGBA &color) {
        Vec3f normal = (vertices[1] - vertices[0]).cross(vertices[2] - vertices[0]);
        const float normal_length = normal.norm();
        if (!std::isfinite(normal_length) ||
            normal_length <= std::numeric_limits<float>::epsilon())
            return;
        normal /= normal_length;

        const Vec3f offset = normal * kSurfaceColorPreviewOffset;
        candidate.add_vertex(vertices[0] + offset, normal, color);
        candidate.add_vertex(vertices[1] + offset, normal, color);
        candidate.add_vertex(vertices[2] + offset, normal, color);
        candidate.add_triangle(vertex_index, vertex_index + 1, vertex_index + 2);
        vertex_index += 3;
    };

    for (const RgbaFacetLeafTriangle &leaf : leaves) {
        if (ctl.was_canceled())
            return false;
        const Vec3f local_position =
            (leaf.vertices[0] + leaf.vertices[1] + leaf.vertices[2]) / 3.f;
        const std::optional<ColorRGBA> color = preview_color(
            composite_surface_color_preview(leaf.rgba, background), local_position);
        if (!color)
            return false;
        append_triangle(leaf.vertices, *color);
    }

    // A successful bounded decode has already validated uniqueness and range of
    // every mapped source triangle, so these indices are safe to materialize.
    std::vector<bool> mapped_triangles(mesh.indices.size(), false);
    for (const SurfaceColorFacetMapping &mapping : facets.triangles_to_split) {
        if (ctl.was_canceled())
            return false;
        mapped_triangles[size_t(mapping.triangle_idx)] = true;
    }
    for (size_t triangle_idx = 0; triangle_idx < mesh.indices.size(); ++triangle_idx) {
        if (ctl.was_canceled())
            return false;
        if (mapped_triangles[triangle_idx])
            continue;
        const Vec3i32 &indices = mesh.indices[triangle_idx];
        for (size_t corner = 0; corner < 3; ++corner) {
            if (indices[corner] < 0 || size_t(indices[corner]) >= mesh.vertices.size())
                return false;
        }
        const std::array<Vec3f, 3> vertices {
            mesh.vertices[size_t(indices[0])],
            mesh.vertices[size_t(indices[1])],
            mesh.vertices[size_t(indices[2])]
        };
        const Vec3f local_position =
            (vertices[0] + vertices[1] + vertices[2]) / 3.f;
        const std::optional<ColorRGBA> color =
            preview_color(background, local_position);
        if (!color)
            return false;
        append_triangle(vertices, *color);
    }

    if (candidate.is_empty())
        return false;
    geometry = std::move(candidate);
    return true;
}

bool build_surface_texture_preview_geometry(
    const ImageTextureData &texture,
    const indexed_triangle_set &mesh,
    GUI::GLModel::Geometry &geometry,
    const GUI::Job::Ctl &ctl)
{
    if (ctl.was_canceled() || !texture.valid() ||
        texture.triangle_uvs.size() != mesh.indices.size() ||
        mesh.indices.empty())
        return false;

    size_t preview_triangles = 0;
    for (const SurfaceTriangleUv &triangle_uv : texture.triangle_uvs) {
        if (ctl.was_canceled())
            return false;
        preview_triangles += triangle_uv.valid != 0 ? 1 : 0;
    }
    if (preview_triangles == 0 || preview_triangles > size_t(std::numeric_limits<GLsizei>::max()) / 3)
        return false;

    GUI::GLModel::Geometry candidate;
    candidate.format = { GUI::GLModel::Geometry::EPrimitiveType::Triangles,
                         GUI::GLModel::Geometry::EVertexLayout::P3N3T2 };
    const size_t preview_vertices = preview_triangles * 3;
    if (preview_vertices > candidate.vertices.max_size() /
            GUI::GLModel::Geometry::vertex_stride_floats(candidate.format) ||
        preview_vertices > candidate.indices.max_size())
        return false;
    candidate.reserve_vertices(preview_vertices);
    candidate.reserve_indices(preview_vertices);

    unsigned int vertex_index = 0;
    for (size_t triangle_idx = 0; triangle_idx < mesh.indices.size(); ++triangle_idx) {
        if (ctl.was_canceled())
            return false;

        const SurfaceTriangleUv &triangle_uv = texture.triangle_uvs[triangle_idx];
        if (triangle_uv.valid == 0)
            continue;

        const Vec3i32 &indices = mesh.indices[triangle_idx];
        for (size_t corner = 0; corner < 3; ++corner) {
            if (indices[corner] < 0 || size_t(indices[corner]) >= mesh.vertices.size() ||
                !triangle_uv.uv[corner].allFinite())
                return false;
        }

        const std::array<Vec3f, 3> vertices {
            mesh.vertices[size_t(indices[0])],
            mesh.vertices[size_t(indices[1])],
            mesh.vertices[size_t(indices[2])]
        };
        Vec3f normal = (vertices[1] - vertices[0]).cross(vertices[2] - vertices[0]);
        const float normal_length = normal.norm();
        if (!std::isfinite(normal_length) ||
            normal_length <= std::numeric_limits<float>::epsilon())
            continue;
        normal /= normal_length;

        // Per-triangle vertices are intentional: UV discontinuities at atlas
        // seams must not be welded or interpolated across adjacent triangles.
        const Vec3f offset = normal * kSurfaceColorPreviewOffset;
        for (size_t corner = 0; corner < 3; ++corner)
            candidate.add_vertex(vertices[corner] + offset, normal, triangle_uv.uv[corner]);
        candidate.add_triangle(vertex_index, vertex_index + 1, vertex_index + 2);
        vertex_index += 3;
    }

    if (candidate.is_empty())
        return false;
    geometry = std::move(candidate);
    return true;
}

std::shared_ptr<SurfaceTexturePreviewLayoutState> find_or_start_surface_region_layout(
    std::shared_ptr<SurfaceTexturePreviewLayoutState> previous,
    std::shared_ptr<const TriangleMesh> mesh)
{
    if (previous != nullptr && previous->mesh == mesh &&
        previous->status.load(std::memory_order_acquire) != SurfaceTexturePreviewLayoutState::Status::Canceled)
        return previous;
    try {
        if (!surface_color_preview_worker_pool().has_idle_worker())
            return nullptr;
        auto state = std::make_shared<SurfaceTexturePreviewLayoutState>();
        state->mesh = std::move(mesh);
        const auto process = [state](GUI::Job::Ctl &ctl) {
            bool success = false;
            bool canceled = false;
            const auto should_cancel = [&] {
                canceled = canceled || ctl.was_canceled() || state.use_count() == 1;
                return canceled;
            };
            try {
                if (state->mesh != nullptr && !should_cancel()) {
                    auto layout = build_mesh_texture_atlas_layout(state->mesh->its, {}, should_cancel);
                    if (layout.succeeded() && !should_cancel()) {
                        state->texture = std::make_shared<const ImageTextureData>(std::move(layout.texture));
                        success = true;
                    }
                }
            } catch (...) {
                success = false;
            }
            state->status.store(canceled ? SurfaceTexturePreviewLayoutState::Status::Canceled :
                success ? SurfaceTexturePreviewLayoutState::Status::Ready :
                SurfaceTexturePreviewLayoutState::Status::Failed, std::memory_order_release);
        };
        return surface_color_preview_worker_pool().submit(process) ? state : nullptr;
    } catch (...) {
        return nullptr;
    }
}

std::shared_ptr<SurfaceColorPreviewBuildState> find_or_start_surface_texture_preview_build(
    const SurfaceTexturePreviewCacheKey &cache_key,
    std::shared_ptr<const ImageTextureData> texture,
    std::shared_ptr<const TriangleMesh> mesh)
{
    for (auto it = s_surface_texture_preview_build_cache.begin();
         it != s_surface_texture_preview_build_cache.end();) {
        if (it->second.expired())
            it = s_surface_texture_preview_build_cache.erase(it);
        else
            ++it;
    }

    const auto existing = s_surface_texture_preview_build_cache.find(cache_key);
    if (existing != s_surface_texture_preview_build_cache.end()) {
        if (std::shared_ptr<SurfaceColorPreviewBuildState> state = existing->second.lock())
            return state;
        s_surface_texture_preview_build_cache.erase(existing);
    }
    if (texture == nullptr || mesh == nullptr)
        return nullptr;

    try {
        if (!surface_color_preview_worker_pool().has_idle_worker())
            return nullptr;
    } catch (...) {
        return nullptr;
    }

    std::shared_ptr<SurfaceColorPreviewBuildState> state;
    try {
        state = std::make_shared<SurfaceColorPreviewBuildState>();
        state->source_mesh = mesh;
    } catch (...) {
        return nullptr;
    }

    const auto process = [state, texture = std::move(texture),
                          mesh = std::move(mesh)](GUI::Job::Ctl &ctl) {
        bool success = false;
        try {
            GUI::GLModel::Geometry geometry;
            if (!ctl.was_canceled() &&
                build_surface_texture_preview_geometry(*texture, mesh->its, geometry, ctl) &&
                !ctl.was_canceled()) {
                {
                    std::lock_guard<std::mutex> lock(state->geometry_mutex);
                    state->geometry.emplace(std::move(geometry));
                }
                success = true;
            }
        } catch (...) {
            success = false;
        }
        state->status.store(success ? SurfaceColorPreviewBuildState::Status::Ready :
                                      SurfaceColorPreviewBuildState::Status::Failed,
                            std::memory_order_release);
    };

    bool queued = false;
    try {
        queued = surface_color_preview_worker_pool().submit(std::move(process));
    } catch (...) {
        return nullptr;
    }
    if (!queued)
        return nullptr;

    try {
        s_surface_texture_preview_build_cache[cache_key] = state;
    } catch (...) {
        // Sharing is optional; this GLVolume still owns the submitted state.
    }
    return state;
}

std::shared_ptr<SurfaceColorPreviewBuildState> find_or_start_surface_color_preview_build(
    const SurfaceColorPreviewRenderCacheKey &cache_key,
    const RgbaFacetsData *facets,
    std::shared_ptr<const TriangleMesh> mesh,
    SurfaceColorPreviewSpecification specification,
    std::shared_ptr<const TextureMappingTargetColorResolver> target_colors)
{
    for (auto it = s_surface_color_preview_build_cache.begin();
         it != s_surface_color_preview_build_cache.end();) {
        if (it->second.expired())
            it = s_surface_color_preview_build_cache.erase(it);
        else
            ++it;
    }

    const auto existing = s_surface_color_preview_build_cache.find(cache_key);
    if (existing != s_surface_color_preview_build_cache.end()) {
        if (std::shared_ptr<SurfaceColorPreviewBuildState> state = existing->second.lock())
            return state;
        s_surface_color_preview_build_cache.erase(existing);
    }

    try {
        // Avoid copying a potentially large facet tree on every poll while
        // both bounded worker lanes are occupied.
        if (!surface_color_preview_worker_pool().has_idle_worker())
            return nullptr;
    } catch (...) {
        return nullptr;
    }

    std::shared_ptr<SurfaceColorPreviewBuildState> state;
    std::shared_ptr<const RgbaFacetsData> frozen_facets;
    try {
        state = std::make_shared<SurfaceColorPreviewBuildState>();
        state->source_mesh = mesh;
        const RgbaFacetsData *targets = facets != nullptr ? facets :
            target_colors != nullptr ? target_colors->painted_targets() : nullptr;
        frozen_facets = targets != nullptr ? std::make_shared<const RgbaFacetsData>(*targets) :
                                           std::make_shared<const RgbaFacetsData>();
    } catch (...) {
        // Snapshot/allocation failures are retryable. Do not cache a Failed
        // state because the next render tick may have enough resources.
        return nullptr;
    }

    const auto process = [state, frozen_facets = std::move(frozen_facets),
                          mesh = std::move(mesh),
                          specification = std::move(specification)](GUI::Job::Ctl &ctl) {
        bool success = false;
        try {
            GUI::GLModel::Geometry geometry;
            if (!ctl.was_canceled() && mesh != nullptr &&
                build_surface_color_preview_geometry(
                    *frozen_facets, mesh->its, specification, geometry, ctl) &&
                !ctl.was_canceled()) {
                {
                    std::lock_guard<std::mutex> lock(state->geometry_mutex);
                    state->geometry.emplace(std::move(geometry));
                }
                success = true;
            }
        } catch (...) {
            success = false;
        }

        // A submitted build that cannot decode/materialize its frozen data is
        // a permanent failure for this cache key. Keeping Failed prevents a
        // malformed payload from being rebuilt on every frame.
        state->status.store(success ? SurfaceColorPreviewBuildState::Status::Ready :
                                      SurfaceColorPreviewBuildState::Status::Failed,
                            std::memory_order_release);
    };

    bool queued = false;
    try {
        // Only idle lanes accept jobs, so the pool has no pending-job backlog:
        // at most two immutable snapshots can be in flight.
        queued = surface_color_preview_worker_pool().submit(std::move(process));
    } catch (...) {
        // Worker construction/submission failures are retryable and therefore
        // deliberately do not create a cached Failed state.
        return nullptr;
    }
    if (!queued)
        return nullptr;

    try {
        s_surface_color_preview_build_cache[cache_key] = state;
    } catch (...) {
        // The GLVolume still owns this successfully submitted state. Sharing
        // the result is optional if the weak cache itself cannot allocate.
    }
    return state;
}

bool take_surface_color_preview_geometry(
    const std::shared_ptr<SurfaceColorPreviewBuildState> &state,
    GUI::GLModel::Geometry &geometry)
{
    if (state == nullptr ||
        state->status.load(std::memory_order_acquire) !=
            SurfaceColorPreviewBuildState::Status::Ready)
        return false;

    std::unique_lock<std::mutex> lock(state->geometry_mutex, std::try_to_lock);
    if (!lock.owns_lock() || !state->geometry.has_value() ||
        state->status.load(std::memory_order_relaxed) !=
            SurfaceColorPreviewBuildState::Status::Ready)
        return false;

    geometry = std::move(*state->geometry);
    state->geometry.reset();
    state->status.store(SurfaceColorPreviewBuildState::Status::Consumed,
                        std::memory_order_release);
    return true;
}

bool upload_surface_texture_preview(
    const RgbaRaster &image,
    const ImageTextureSamplingOptions &sampling,
    GUI::GLTexture &texture)
{
    // Full per-triangle UV validation already ran in the background geometry
    // build. Keep the render-thread upload checks constant-time.
    const bool valid_sampling =
        (sampling.address_u == SurfaceTextureAddressMode::Clamp ||
         sampling.address_u == SurfaceTextureAddressMode::Repeat) &&
        (sampling.address_v == SurfaceTextureAddressMode::Clamp ||
         sampling.address_v == SurfaceTextureAddressMode::Repeat) &&
        (sampling.filter == SurfaceTextureFilterMode::Nearest ||
         sampling.filter == SurfaceTextureFilterMode::Bilinear) &&
        (sampling.uv_origin == SurfaceUvOrigin::BottomLeft ||
         sampling.uv_origin == SurfaceUvOrigin::TopLeft);
    if (!image.valid() || !valid_sampling ||
        image.width > uint32_t(std::numeric_limits<int>::max()) ||
        image.height > uint32_t(std::numeric_limits<int>::max()))
        return false;

    GLint max_texture_size = 0;
    glsafe(::glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_texture_size));
    if (max_texture_size <= 0 || image.width > uint32_t(max_texture_size) ||
        image.height > uint32_t(max_texture_size))
        return false;

    GLint previous_active_texture = GL_TEXTURE0;
    GLint previous_texture = 0;
    GLint previous_unpack_alignment = 4;
    GLint previous_unpack_row_length = 0;
    GLint previous_unpack_skip_rows = 0;
    GLint previous_unpack_skip_pixels = 0;
    glsafe(::glGetIntegerv(GL_ACTIVE_TEXTURE, &previous_active_texture));
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture));
    glsafe(::glGetIntegerv(GL_UNPACK_ALIGNMENT, &previous_unpack_alignment));
    glsafe(::glGetIntegerv(GL_UNPACK_ROW_LENGTH, &previous_unpack_row_length));
    glsafe(::glGetIntegerv(GL_UNPACK_SKIP_ROWS, &previous_unpack_skip_rows));
    glsafe(::glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &previous_unpack_skip_pixels));
    glsafe(::glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
    glsafe(::glPixelStorei(GL_UNPACK_ROW_LENGTH, 0));
    glsafe(::glPixelStorei(GL_UNPACK_SKIP_ROWS, 0));
    glsafe(::glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0));

    // GLTexture reads the shared RGBA8 storage directly for this synchronous
    // upload. The unsized GL_RGBA internal format intentionally performs no
    // sRGB decode, matching SurfaceColorData's byte-normalized CPU sampler.
    const bool loaded = texture.load_from_raw_data(
        image.pixels_rgba, image.width, image.height, false, false);
    if (loaded) {
        const GLint wrap_u = sampling.address_u == SurfaceTextureAddressMode::Repeat ?
            GL_REPEAT : GL_CLAMP_TO_EDGE;
        const GLint wrap_v = sampling.address_v == SurfaceTextureAddressMode::Repeat ?
            GL_REPEAT : GL_CLAMP_TO_EDGE;
        const GLint filter = sampling.filter == SurfaceTextureFilterMode::Nearest ?
            GL_NEAREST : GL_LINEAR;
        glsafe(::glBindTexture(GL_TEXTURE_2D, texture.get_id()));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_u));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_v));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0));
    }

    glsafe(::glBindTexture(GL_TEXTURE_2D, previous_texture));
    glsafe(::glPixelStorei(GL_UNPACK_ALIGNMENT, previous_unpack_alignment));
    glsafe(::glPixelStorei(GL_UNPACK_ROW_LENGTH, previous_unpack_row_length));
    glsafe(::glPixelStorei(GL_UNPACK_SKIP_ROWS, previous_unpack_skip_rows));
    glsafe(::glPixelStorei(GL_UNPACK_SKIP_PIXELS, previous_unpack_skip_pixels));
    glsafe(::glActiveTexture(previous_active_texture));
    return loaded;
}

std::shared_ptr<GUI::GLTexture> find_cached_surface_texture_preview(
    const SurfaceTexturePreviewColorCacheKey &cache_key)
{
    for (auto it = s_surface_texture_preview_texture_cache.begin();
         it != s_surface_texture_preview_texture_cache.end();) {
        if (it->second.expired())
            it = s_surface_texture_preview_texture_cache.erase(it);
        else
            ++it;
    }
    const auto cached = s_surface_texture_preview_texture_cache.find(cache_key);
    return cached != s_surface_texture_preview_texture_cache.end() ?
        cached->second.lock() : nullptr;
}

std::shared_ptr<GUI::GLTexture> find_or_upload_surface_texture_preview(
    const SurfaceTexturePreviewColorCacheKey &cache_key,
    const RgbaRaster &image,
    const ImageTextureSamplingOptions &sampling)
{
    if (auto cached = find_cached_surface_texture_preview(cache_key))
        return cached;
    std::shared_ptr<GUI::GLTexture> texture;
    try {
        texture = std::make_shared<GUI::GLTexture>();
        if (!upload_surface_texture_preview(image, sampling, *texture)) {
            BOOST_LOG_TRIVIAL(warning) << "[SurfacePreview] stage=upload_failed signature="
                << std::get<3>(cache_key) << " width=" << image.width << " height=" << image.height;
            return nullptr;
        }
        BOOST_LOG_TRIVIAL(warning) << "[SurfacePreview] stage=uploaded signature="
            << std::get<3>(cache_key) << " texture_id=" << texture->get_id()
            << " width=" << image.width << " height=" << image.height;
        s_surface_texture_preview_texture_cache[cache_key] = texture;
    } catch (...) {
        return nullptr;
    }
    return texture;
}

std::shared_ptr<SurfaceTexturePreviewColorState> find_or_start_surface_texture_color_build(
    const SurfaceTexturePreviewColorCacheKey &cache_key,
    std::shared_ptr<const ImageTextureData> texture,
    std::shared_ptr<const TriangleMesh> mesh,
    SurfaceColorPreviewSpecification specification,
    const RawAtlasInput *raw_atlas,
    std::shared_ptr<const TextureMappingTargetColorResolver> target_colors,
    std::shared_ptr<const TextureMappingRegionBaseSnapshot> region_base)
{
    for (auto it = s_surface_texture_preview_color_build_cache.begin();
         it != s_surface_texture_preview_color_build_cache.end();) {
        if (it->second.expired())
            it = s_surface_texture_preview_color_build_cache.erase(it);
        else
            ++it;
    }
    const auto existing = s_surface_texture_preview_color_build_cache.find(cache_key);
    if (existing != s_surface_texture_preview_color_build_cache.end()) {
        if (auto state = existing->second.lock()) {
            if (state->status.load(std::memory_order_acquire) !=
                    SurfaceTexturePreviewColorState::Status::Canceled)
                return state;
        }
        s_surface_texture_preview_color_build_cache.erase(existing);
    }
    if (texture == nullptr || mesh == nullptr)
        return nullptr;
    try {
        if (!surface_color_preview_worker_pool().has_idle_worker())
            return nullptr;
        auto state = std::make_shared<SurfaceTexturePreviewColorState>();
        std::shared_ptr<const RawAtlasInput> raw_snapshot;
        if (raw_atlas != nullptr)
            raw_snapshot = std::make_shared<RawAtlasInput>(*raw_atlas);
        const auto process = [state, texture = std::move(texture), mesh = std::move(mesh),
                              raw_snapshot = std::move(raw_snapshot),
                              target_colors = std::move(target_colors), region_base = std::move(region_base),
                              specification = std::move(specification),
                              signature = std::get<3>(cache_key)](GUI::Job::Ctl &ctl) {
            const auto started = std::chrono::steady_clock::now();
            BOOST_LOG_TRIVIAL(warning) << "[SurfacePreview] stage=build_started signature=" << signature
                << " width=" << texture->image.width << " height=" << texture->image.height
                << " parameters_valid=" << specification.simulation_parameters_valid
                << " components=" << specification.component_colors.size()
                << " mix_model=" << int(specification.solver_options.mix_model)
                << " dithering=" << specification.solver_options.dithering_enabled;
            bool success = false;
            bool cancellation_requested = false;
            const auto canceled = [&]() {
                // No live volume needs this snapshot after an edit/toggle. Once
                // canceled, a same-key request must retry, not adopt a failed job.
                cancellation_requested = cancellation_requested ||
                    ctl.was_canceled() || state.use_count() == 1;
                return cancellation_requested;
            };
            try {
                auto image = std::make_shared<RgbaRaster>();
                bool built = false;
                if (!canceled() && region_base != nullptr && region_base->has_overrides() && target_colors != nullptr) {
                    SurfaceColorPreviewColorEvaluator evaluator(specification);
                    const SurfaceTextureTargetSamplerWithPosition sample_target =
                        [&, cursor = TextureMappingRegionBaseQueryCursor{}](
                            size_t triangle, const Vec3d &point, const Vec3d &weights) mutable -> std::optional<SolverColorRGB> {
                            const auto sample = raw_snapshot == nullptr ?
                                target_colors->sample_barycentric(triangle, weights, *region_base, cursor) :
                                target_colors->sample_barycentric(triangle, weights, *region_base);
                            if (sample.outcome != TextureMappingSampleOutcome::Hit)
                                return std::nullopt;
                            if (sample.raw_channels != 0) {
                                if (!specification.simulate_result_colors)
                                    return SolverColorRGB{{sample.raw_weights[0], sample.raw_weights[1],
                                        sample.raw_channels > 2 ? sample.raw_weights[2] : sample.raw_weights[0]}};
                                std::array<uint8_t, 4> controls{};
                                for (size_t i = 0; i < sample.raw_channels && i < controls.size(); ++i)
                                    controls[i] = SurfaceTexturePreviewDetail::pack_channel(sample.raw_weights[i]);
                                const auto color = evaluator.color_raw(controls.data(), sample.raw_channels);
                                return color ? std::optional<SolverColorRGB>({{color->r(), color->g(), color->b()}}) : std::nullopt;
                            }
                            // Raw control targets bypass the RGB inverse solver. Their mask
                            // misses still use the same regional RGB target and simulation.
                            if (raw_snapshot != nullptr && specification.simulate_result_colors) {
                                const auto color = evaluator.color(ColorRGBA(sample.rgb[0], sample.rgb[1], sample.rgb[2], 1.f), point.cast<float>());
                                return color ? std::optional<SolverColorRGB>({{color->r(), color->g(), color->b()}}) : std::nullopt;
                            }
                            return sample.rgb;
                        };
                    ImageTextureData targets;
                    const auto base = region_base->base_rgb();
                    built = base && build_surface_texture_target_raster_with_position(
                        *texture, mesh->its, *base, sample_target, targets.image, canceled,
                        // RGB sources and their regional snapshots are immutable/thread safe.
                        // Raw control simulation shares an evaluator and stays scalar.
                        raw_snapshot == nullptr ? 4u : 1u);
                    if (built && (!specification.simulate_result_colors || raw_snapshot != nullptr)) {
                        *image = std::move(targets.image);
                    } else if (built) {
                        targets.triangle_uvs = texture->triangle_uvs;
                        targets.sampling = texture->sampling;
                        targets.uv_map_generator_version = texture->uv_map_generator_version;
                        built = build_surface_texture_preview_raster(targets, mesh->its, specification, *image, canceled);
                    }
                } else if (!canceled() && raw_snapshot != nullptr) {
                    built = build_raw_atlas_preview_raster(
                        *raw_snapshot, *texture, specification, *image, canceled);
                } else if (!canceled() && target_colors != nullptr &&
                           texture->image.alpha_mode == RgbaRasterAlphaMode::Straight) {
                    const SurfaceTextureTargetSamplerBarycentric sample_target =
                        [target_colors](size_t triangle, const Vec3d &weights) -> std::optional<SolverColorRGB> {
                            const auto sample = target_colors->sample_barycentric(triangle, weights);
                            return sample.outcome == TextureMappingSampleOutcome::Hit && sample.raw_channels == 0 ?
                                std::optional<SolverColorRGB>(sample.rgb) : std::nullopt;
                        };
                    ImageTextureData targets;
                    const auto base = target_colors->base_rgb();
                    built = base && build_surface_texture_target_raster_barycentric(
                        *texture, mesh->its, *base, sample_target, targets.image, canceled);
                    if (built && !specification.simulate_result_colors) {
                        *image = std::move(targets.image);
                    } else if (built) {
                        targets.triangle_uvs = texture->triangle_uvs;
                        targets.sampling = texture->sampling;
                        targets.uv_map_generator_version = texture->uv_map_generator_version;
                        built = build_surface_texture_preview_raster(
                            targets, mesh->its, specification, *image, canceled);
                    }
                } else if (!canceled()) {
                    built = build_surface_texture_preview_raster(
                        *texture, mesh->its, specification, *image, canceled);
                }
                if (built && !canceled()) {
                    state->image = std::move(image);
                    success = true;
                }
            } catch (...) {
                success = false;
            }
            const bool was_canceled = canceled();
            BOOST_LOG_TRIVIAL(warning) << "[SurfacePreview] stage=build_finished signature=" << signature
                << " success=" << success << " canceled=" << was_canceled
                << " elapsed_ms=" << std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - started).count();
            if (!success && !was_canceled)
                BOOST_LOG_TRIVIAL(warning)
                    << "Surface texture result-color preview could not be built."
                    << " parameters_valid=" << specification.simulation_parameters_valid
                    << " components=" << specification.component_colors.size()
                    << " outer_width=" << specification.base_outer_width_mm
                    << " layer_height=" << specification.layer_height_mm
                    << " strength=" << specification.global_strength
                    << " min_width=" << specification.minimum_outer_width_mm
                    << " max_width=" << specification.maximum_outer_width_mm
                    << " dithering=" << specification.solver_options.dithering_enabled
                    << " atlas_version=" << texture->uv_map_generator_version;
            state->status.store(was_canceled ? SurfaceTexturePreviewColorState::Status::Canceled :
                                success ? SurfaceTexturePreviewColorState::Status::Ready :
                                          SurfaceTexturePreviewColorState::Status::Failed,
                                std::memory_order_release);
        };
        if (!surface_color_preview_worker_pool().submit(process))
            return nullptr;
        // Sharing is optional; a submitted job still belongs to this volume if
        // allocating the weak cache entry fails.
        try { s_surface_texture_preview_color_build_cache[cache_key] = state; }
        catch (...) {}
        return state;
    } catch (...) {
        return nullptr;
    }
}

struct SurfaceTexturePreviewBindingState
{
    GLint active_texture{GL_TEXTURE0};
    GLint texture_2d{0};
};

SurfaceTexturePreviewBindingState bind_surface_texture_preview(GLuint texture_id)
{
    SurfaceTexturePreviewBindingState state;
    glsafe(::glGetIntegerv(GL_ACTIVE_TEXTURE, &state.active_texture));
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glGetIntegerv(GL_TEXTURE_BINDING_2D, &state.texture_2d));
    glsafe(::glBindTexture(GL_TEXTURE_2D, texture_id));
    return state;
}

void restore_surface_texture_preview_binding(
    const SurfaceTexturePreviewBindingState &state)
{
    glsafe(::glBindTexture(GL_TEXTURE_2D, state.texture_2d));
    glsafe(::glActiveTexture(state.active_texture));
}

struct SurfaceColorPreviewRenderState
{
    GLboolean blend_enabled{GL_FALSE};
    GLboolean polygon_offset_fill_enabled{GL_FALSE};
    GLboolean cull_face_enabled{GL_FALSE};
    GLint cull_face_mode{GL_BACK};
    GLint front_face{GL_CCW};
    GLboolean depth_mask{GL_TRUE};
    GLint depth_func{GL_LESS};
    GLint blend_src_rgb{GL_ONE};
    GLint blend_dst_rgb{GL_ZERO};
    GLint blend_src_alpha{GL_ONE};
    GLint blend_dst_alpha{GL_ZERO};
    GLfloat polygon_offset_factor{0.f};
    GLfloat polygon_offset_units{0.f};
};

SurfaceColorPreviewRenderState begin_surface_color_preview_render()
{
    SurfaceColorPreviewRenderState state;
    state.blend_enabled = glIsEnabled(GL_BLEND);
    state.polygon_offset_fill_enabled = glIsEnabled(GL_POLYGON_OFFSET_FILL);
    state.cull_face_enabled = glIsEnabled(GL_CULL_FACE);
    glsafe(::glGetIntegerv(GL_CULL_FACE_MODE, &state.cull_face_mode));
    glsafe(::glGetIntegerv(GL_FRONT_FACE, &state.front_face));
    glsafe(::glGetBooleanv(GL_DEPTH_WRITEMASK, &state.depth_mask));
    glsafe(::glGetIntegerv(GL_DEPTH_FUNC, &state.depth_func));
    glsafe(::glGetIntegerv(GL_BLEND_SRC_RGB, &state.blend_src_rgb));
    glsafe(::glGetIntegerv(GL_BLEND_DST_RGB, &state.blend_dst_rgb));
    glsafe(::glGetIntegerv(GL_BLEND_SRC_ALPHA, &state.blend_src_alpha));
    glsafe(::glGetIntegerv(GL_BLEND_DST_ALPHA, &state.blend_dst_alpha));
    glsafe(::glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &state.polygon_offset_factor));
    glsafe(::glGetFloatv(GL_POLYGON_OFFSET_UNITS, &state.polygon_offset_units));

    glsafe(::glDisable(GL_CULL_FACE));
    glsafe(::glDisable(GL_BLEND));
    // Keep the caller's depth-write state. Prepare owns this opaque overlay;
    // all other GL state touched by the pass is restored on exit.
    glsafe(::glDepthFunc(GL_LEQUAL));
    glsafe(::glEnable(GL_POLYGON_OFFSET_FILL));
    glsafe(::glPolygonOffset(-1.f, -1.f));
    return state;
}

void end_surface_color_preview_render(const SurfaceColorPreviewRenderState &state)
{
    glsafe(::glFrontFace(state.front_face));
    glsafe(::glCullFace(state.cull_face_mode));
    if (state.cull_face_enabled)
        glsafe(::glEnable(GL_CULL_FACE));
    else
        glsafe(::glDisable(GL_CULL_FACE));
    glsafe(::glPolygonOffset(state.polygon_offset_factor, state.polygon_offset_units));
    if (state.polygon_offset_fill_enabled)
        glsafe(::glEnable(GL_POLYGON_OFFSET_FILL));
    else
        glsafe(::glDisable(GL_POLYGON_OFFSET_FILL));
    glsafe(::glDepthFunc(state.depth_func));
    glsafe(::glDepthMask(state.depth_mask));
    glsafe(::glBlendFuncSeparate(state.blend_src_rgb, state.blend_dst_rgb,
                                 state.blend_src_alpha, state.blend_dst_alpha));
    if (state.blend_enabled)
        glsafe(::glEnable(GL_BLEND));
    else
        glsafe(::glDisable(GL_BLEND));
}

enum class LodRenderPath { High, Middle, Small, MiddleFallback, SmallFallback, Painted, Range, Wireframe, Outline };

struct LodRenderBucket
{
    std::uint64_t draw_calls{0};
    std::uint64_t submitted_indices{0};
};

struct LodRenderStats
{
    LodRenderBucket                       high;
    LodRenderBucket                       middle;
    LodRenderBucket                       small_lod;
    LodRenderBucket                       middle_fallback;
    LodRenderBucket                       small_fallback;
    LodRenderBucket                       painted;
    LodRenderBucket                       range;
    LodRenderBucket                       wireframe;
    LodRenderBucket                       outline;
    std::uint64_t                         frames{0};
    std::chrono::steady_clock::time_point window_start;

    std::uint64_t total_draw_calls() const
    {
        return high.draw_calls + middle.draw_calls + small_lod.draw_calls + middle_fallback.draw_calls + small_fallback.draw_calls +
               painted.draw_calls + range.draw_calls + wireframe.draw_calls + outline.draw_calls;
    }

    void reset()
    {
        high            = {};
        middle          = {};
        small_lod       = {};
        middle_fallback = {};
        small_fallback  = {};
        painted         = {};
        range           = {};
        wireframe       = {};
        outline         = {};
        frames          = 0;
    }
};

std::array<LodRenderStats, 3> s_lod_render_stats;
int                           s_lod_current_canvas_type = 0;
bool                          s_lod_frame_active        = false;
bool                          s_lod_scene_pass_active   = false;

class LodRenderPassScope
{
public:
    explicit LodRenderPassScope(bool active) : m_previous(s_lod_scene_pass_active) { s_lod_scene_pass_active = active; }
    ~LodRenderPassScope() { s_lod_scene_pass_active = m_previous; }

private:
    bool m_previous;
};

int normalize_lod_canvas_type(int canvas_type) { return canvas_type >= 0 && canvas_type < 3 ? canvas_type : 0; }

const char* lod_canvas_name(int canvas_type)
{
    switch (canvas_type) {
    case 0: return "prepare";
    case 1: return "preview";
    case 2: return "assemble";
    default: return "unknown";
    }
}

const char* lod_level_name(LOD_LEVEL lod)
{
    switch (lod) {
    case LOD_LEVEL::MIDDLE: return "middle";
    case LOD_LEVEL::SMALL: return "small";
    default: return "high";
    }
}

std::uintptr_t lod_mesh_id(const TriangleMesh* mesh) { return reinterpret_cast<std::uintptr_t>(mesh); }

void record_lod_render(LodRenderPath path, size_t submitted_indices, size_t draw_calls = 1)
{
    if (!s_lod_frame_active || !s_lod_scene_pass_active)
        return;

    LodRenderStats&  stats  = s_lod_render_stats[normalize_lod_canvas_type(s_lod_current_canvas_type)];
    LodRenderBucket* bucket = nullptr;
    switch (path) {
    case LodRenderPath::High: bucket = &stats.high; break;
    case LodRenderPath::Middle: bucket = &stats.middle; break;
    case LodRenderPath::Small: bucket = &stats.small_lod; break;
    case LodRenderPath::MiddleFallback: bucket = &stats.middle_fallback; break;
    case LodRenderPath::SmallFallback: bucket = &stats.small_fallback; break;
    case LodRenderPath::Painted: bucket = &stats.painted; break;
    case LodRenderPath::Range: bucket = &stats.range; break;
    case LodRenderPath::Wireframe: bucket = &stats.wireframe; break;
    case LodRenderPath::Outline: bucket = &stats.outline; break;
    }
    if (bucket == nullptr)
        return;
    bucket->draw_calls += draw_calls;
    bucket->submitted_indices += submitted_indices;
}
} // namespace

void begin_lod_render_diagnostics(int canvas_type)
{
    s_lod_current_canvas_type = normalize_lod_canvas_type(canvas_type);
    s_lod_frame_active        = true;
    LodRenderStats& stats     = s_lod_render_stats[s_lod_current_canvas_type];
    if (stats.window_start.time_since_epoch().count() == 0)
        stats.window_start = std::chrono::steady_clock::now();
}

void report_lod_render_diagnostics(int canvas_type)
{
    s_lod_frame_active                     = false;
    const int       normalized_canvas_type = normalize_lod_canvas_type(canvas_type);
    LodRenderStats& stats                  = s_lod_render_stats[normalized_canvas_type];
    if (stats.window_start.time_since_epoch().count() == 0)
        stats.window_start = std::chrono::steady_clock::now();

    ++stats.frames;
    const auto   now        = std::chrono::steady_clock::now();
    const double elapsed_ms = std::chrono::duration<double, std::milli>(now - stats.window_start).count();
    if (elapsed_ms < 2000.0)
        return;

    if (stats.total_draw_calls() > 0) {
        BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=render_summary canvas=" << lod_canvas_name(normalized_canvas_type)
                                   << " interval_ms=" << elapsed_ms << " frames=" << stats.frames << " high_calls=" << stats.high.draw_calls
                                   << " high_indices=" << stats.high.submitted_indices << " middle_calls=" << stats.middle.draw_calls
                                   << " middle_indices=" << stats.middle.submitted_indices << " small_calls=" << stats.small_lod.draw_calls
                                   << " small_indices=" << stats.small_lod.submitted_indices
                                   << " middle_fallback_calls=" << stats.middle_fallback.draw_calls
                                   << " middle_fallback_indices=" << stats.middle_fallback.submitted_indices
                                   << " small_fallback_calls=" << stats.small_fallback.draw_calls
                                   << " small_fallback_indices=" << stats.small_fallback.submitted_indices
                                   << " painted_calls=" << stats.painted.draw_calls
                                   << " painted_indices=" << stats.painted.submitted_indices << " range_calls=" << stats.range.draw_calls
                                   << " range_indices=" << stats.range.submitted_indices
                                   << " wireframe_calls=" << stats.wireframe.draw_calls
                                   << " wireframe_indices=" << stats.wireframe.submitted_indices
                                   << " outline_calls=" << stats.outline.draw_calls
                                   << " outline_indices=" << stats.outline.submitted_indices;
    }

    stats.reset();
    stats.window_start = now;
}

namespace {

template<class Log> void append_scene_process_memory(Log& log)
{
    uint64_t working_set = 0u, private_commit = 0u;
    bool process_valid = false;
#ifdef _WIN32
    // Read-only query; resolve dynamically to avoid a new psapi link dependency.
    using Query = BOOL (WINAPI*)(HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD);
    static const auto query = reinterpret_cast<Query>(::GetProcAddress(
        ::GetModuleHandleW(L"kernel32.dll"), "K32GetProcessMemoryInfo"));
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (query && query(::GetCurrentProcess(), reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&counters), sizeof(counters))) {
        process_valid = true;
        working_set = counters.WorkingSetSize;
        private_commit = counters.PrivateUsage;
    }
#endif
    const auto machine = surface_paint_query_host_memory();
    log << " process_memory_valid=" << int(process_valid)
        << " process_working_set_bytes=" << working_set
        << " process_private_commit_bytes=" << private_commit
        << " system_available_valid=" << int(machine.available_valid)
        << " system_available_bytes=" << machine.available_bytes;
}

// Stage diagnostics only: no traversal of mesh/paint leaves, resource accounting
// mutation, GL query, allocation, wait, or display/admission decision is added.
void log_scene_legacy_memory(const GLVolume& cache, const char* boundary, const ModelVolume* volume,
    ObjectBase::Timestamp cache_timestamp, std::vector<GUI::GLModel>& models,
    const std::vector<indexed_triangle_set>* its_per_color = nullptr, int color = -1) noexcept
{
    if (!PaintProfiling::enabled()) return;
    try {
        uint64_t its_vertices = 0u, its_triangles = 0u;
        uint64_t its_vertex_size = 0u, its_vertex_capacity = 0u, its_index_size = 0u, its_index_capacity = 0u;
        if (its_per_color != nullptr) for (const auto& its : *its_per_color) {
            its_vertices += its.vertices.size(); its_triangles += its.indices.size();
            its_vertex_size += uint64_t(its.vertices.size()) * sizeof(stl_vertex);
            its_vertex_capacity += uint64_t(its.vertices.capacity()) * sizeof(stl_vertex);
            its_index_size += uint64_t(its.indices.size()) * sizeof(stl_triangle_vertex_indices);
            its_index_capacity += uint64_t(its.indices.capacity()) * sizeof(stl_triangle_vertex_indices);
        }
        uint64_t cpu_size = 0u, cpu_capacity = 0u, vbo_bytes = 0u, ibo_bytes = 0u;
        size_t owner_count = 0u, buffer_count = 0u, aliases = 0u, unobserved = 0u;
        std::array<const void*, 256> owners{};
        std::array<unsigned int, 512> buffers{};
        const void* selected_owner = nullptr;
        for (size_t index = 0u; index < models.size(); ++index) {
            auto& model = models[index];
            const auto owner = model.get_render_data();
            if (!owner) { ++unobserved; continue; }
            if (color >= 0 && index == size_t(color)) selected_owner = owner.get();
            bool seen = false;
            for (size_t i = 0u; i < owner_count; ++i) seen |= owners[i] == owner.get();
            if (!seen && owner_count < owners.size()) {
                owners[owner_count++] = owner.get();
                const auto& data = owner->geometry;
                cpu_size += uint64_t(data.vertices.size()) * sizeof(float) + uint64_t(data.indices.size()) * sizeof(unsigned int);
                cpu_capacity += uint64_t(data.vertices.capacity()) * sizeof(float) + uint64_t(data.indices.capacity()) * sizeof(unsigned int);
            } else if (!seen) ++unobserved;
            const auto observe_buffer = [&](unsigned int name, uint64_t bytes, uint64_t& sum) {
                if (name == 0u) return;
                for (size_t i = 0u; i < buffer_count; ++i) if (buffers[i] == name) { ++aliases; return; }
                if (buffer_count == buffers.size()) { ++unobserved; return; }
                buffers[buffer_count++] = name;
                sum += bytes;
            };
            observe_buffer(owner->vbo_id, model.vertices_size_bytes(), vbo_bytes);
            observe_buffer(owner->ibo_id, model.indices_size_bytes(), ibo_bytes);
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_scene_legacy_memory boundary=" << boundary
                << " cache_id=" << reinterpret_cast<uintptr_t>(&cache)
                << " object_idx=" << cache.object_idx() << " volume_idx=" << cache.volume_idx()
                << " volume_id=" << (volume != nullptr ? volume->id().id : 0u)
                << " annotation_timestamp=" << (volume != nullptr ? volume->mmu_segmentation_facets.timestamp() : 0u)
                << " cache_annotation_timestamp=" << cache_timestamp
                << " source_facets=" << (volume != nullptr ? volume->mesh().facets_count() : 0u)
                << " color=" << color << " render_data_id=" << reinterpret_cast<uintptr_t>(selected_owner)
                << " its_live=" << int(its_per_color != nullptr)
                << " its_vertices=" << its_vertices << " its_triangles=" << its_triangles
                << " its_vertex_size_bytes=" << its_vertex_size << " its_vertex_capacity_bytes=" << its_vertex_capacity
                << " its_index_size_bytes=" << its_index_size << " its_index_capacity_bytes=" << its_index_capacity
                << " cache_models=" << models.size() << " cache_cpu_size_bytes=" << cpu_size
                << " cache_cpu_capacity_bytes=" << cpu_capacity
                << " cache_vbo_requested_bytes=" << vbo_bytes << " cache_ibo_requested_bytes=" << ibo_bytes
                << " cache_buffer_count=" << buffer_count << " aliases=" << aliases << " unobserved=" << unobserved;
            append_scene_process_memory(log);
            log << " scope=legacy_scene_cache accounting_domains_overlap=1 driver_residency_unmeasured=1";
        });
    } catch (...) {
        // Optional measurement must not change a display/annotation operation.
    }
}
} // namespace

const float GLVolume::SinkingContours::HalfWidth = 0.25f;

void GLVolume::SinkingContours::render()
{
    update();

    GLShaderProgram* shader = GUI::wxGetApp().get_current_shader();
    if (shader == nullptr)
        return;

    const GUI::Camera& camera = GUI::wxGetApp().plater()->get_camera();
    shader->set_uniform("view_model_matrix", camera.get_view_matrix() * Geometry::assemble_transform(m_shift));
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());
    m_model.render();
}

void GLVolume::SinkingContours::update()
{
    const int object_idx = m_parent.object_idx();
    const Model& model = GUI::wxGetApp().plater()->model();

    if (0 <= object_idx && object_idx < int(model.objects.size()) && m_parent.is_sinking() && !m_parent.is_below_printbed()) 
    {
        const BoundingBoxf3& box = m_parent.transformed_convex_hull_bounding_box();

        Geometry::Transformation world_matrix(m_parent.world_matrix());

        if (!m_old_box.size().isApprox(box.size()) || m_old_box.min.z() != box.min.z() || !m_old_matrix_no_offset.get_matrix().isApprox(world_matrix.get_matrix_no_offset())) 
        {
			m_old_matrix_no_offset.set_matrix(world_matrix.get_matrix());
			m_old_matrix_no_offset.reset_offset();

            m_old_box = box;
            m_shift = Vec3d::Zero();

            const TriangleMesh& mesh = model.objects[object_idx]->volumes[m_parent.volume_idx()]->mesh();

            m_model.reset();
            GUI::GLModel::Geometry init_data;
            init_data.format = { GUI::GLModel::Geometry::EPrimitiveType::Triangles, GUI::GLModel::Geometry::EVertexLayout::P3 };
            //init_data.color = ColorRGBA::WHITE();
            unsigned int vertices_counter = 0;
            MeshSlicingParams slicing_params;
            //slicing_params.trafo = m_parent.world_matrix();          
            slicing_params.trafo = world_matrix.get_matrix();
            const Polygons polygons = union_(slice_mesh(mesh.its, 0.0f, slicing_params));
            
            for (const ExPolygon& expoly : diff_ex(expand(polygons, float(scale_(HalfWidth))), shrink(polygons, float(scale_(HalfWidth))))) 
            {
                const std::vector<Vec3d> triangulation = triangulate_expolygon_3d(expoly);
                init_data.reserve_vertices(init_data.vertices_count() + triangulation.size());
                init_data.reserve_indices(init_data.indices_count() + triangulation.size());
                
                for (const Vec3d& v : triangulation) 
                {
                    init_data.add_vertex((Vec3f)(v.cast<float>() + 0.015f * Vec3f::UnitZ())); // add a small positive z to avoid z-fighting
                    ++vertices_counter;
                    if (vertices_counter % 3 == 0)
                        init_data.add_triangle(vertices_counter - 3, vertices_counter - 2, vertices_counter - 1);
                }
            }
            m_model.init_from(std::move(init_data));
            m_model.set_color(ColorRGBA::WHITE());
        }
        else
            m_shift = box.center() - m_old_box.center();
    }
    else
        m_model.reset();
}

ColorRGBA GLVolume::DISABLED_COLOR    = ColorRGBA::DARK_GRAY();
ColorRGBA GLVolume::SLA_SUPPORT_COLOR = ColorRGBA::LIGHT_GRAY();
ColorRGBA GLVolume::SLA_PAD_COLOR     = { 0.0f, 0.2f, 0.0f, 1.0f };
// BBS
ColorRGBA GLVolume::NEUTRAL_COLOR     = { 0.8f, 0.8f, 0.8f, 1.0f };
ColorRGBA GLVolume::UNPRINTABLE_COLOR = { 0.0f, 0.0f, 0.0f, 0.5f };

ColorRGBA GLVolume::MODEL_MIDIFIER_COL   = {1.0f, 1.0f, 0.0f, 0.6f};
ColorRGBA GLVolume::MODEL_NEGTIVE_COL    = {0.3f, 0.3f, 0.3f, 0.4f};
ColorRGBA GLVolume::SUPPORT_ENFORCER_COL = {0.3f, 0.3f, 1.0f, 0.4f};
ColorRGBA GLVolume::SUPPORT_BLOCKER_COL  = {1.0f, 0.3f, 0.3f, 0.4f};

ColorRGBA GLVolume::MODEL_HIDDEN_COL  = {0.f, 0.f, 0.f, 0.3f};

std::array<ColorRGBA, 5> GLVolume::MODEL_COLOR = { {
    { 1.0f, 1.0f, 0.0f, 1.f },
    { 1.0f, 0.5f, 0.5f, 1.f },
    { 0.5f, 1.0f, 0.5f, 1.f },
    { 0.5f, 0.5f, 1.0f, 1.f },
    { 1.0f, 1.0f, 0.0f, 1.f }
} };

float               GLVolume::LOD_HIGH_ZOOM          = 3.5f;
float               GLVolume::LOD_MIDDLE_ZOOM        = 2.8f;
float               GLVolume::LOD_SMALL_ZOOM         = 1.4f;
float               GLVolume::LAST_CAMERA_ZOOM_VALUE = 0.0f;
const float         ZOOM_THRESHOLD                   = 0.3f;
const unsigned char LOD_UPDATE_FREQUENCY             = 20;
const Vec2i32         LOD_SCREEN_MIN                   = Vec2i32(60, 50);
const Vec2i32         LOD_SCREEN_MAX                   = Vec2i32(80, 70);

Vec2f calc_pt_in_screen(const Vec3d& pt, const Matrix4d& view_proj_mat, int window_width, int window_height)
{
    auto  tran = view_proj_mat;
    Vec4d temp_center(pt.x(), pt.y(), pt.z(), 1.0);
    Vec4d temp_ndc          = tran * temp_center;
    Vec3d screen_box_center = Vec3d(temp_ndc.x(), temp_ndc.y(), temp_ndc.z()) / temp_ndc.w();

    float x = 0.5f * (1 + screen_box_center(0)) * window_width;
    float y = 0.5f * (1 - screen_box_center(1)) * window_height;
    return Vec2f(x, y);
}

LOD_LEVEL calc_volume_box_in_screen_bigger_than_threshold(const BoundingBoxf3& v_box_in_world,
                                                          const Matrix4d&      view_proj_mat,
                                                          int                  window_width,
                                                          int                  window_height)
{
    auto s_min  = calc_pt_in_screen(v_box_in_world.min, view_proj_mat, window_width, window_height);
    auto s_max  = calc_pt_in_screen(v_box_in_world.max, view_proj_mat, window_width, window_height);
    auto size_x = abs(s_max.x() - s_min.x());
    auto size_y = abs(s_max.y() - s_min.y());
    if (size_x >= LOD_SCREEN_MAX.x() || size_y >= LOD_SCREEN_MAX.y()) {
        return LOD_LEVEL::HIGH;
    }
    if (size_x <= LOD_SCREEN_MIN.x() && size_y <= LOD_SCREEN_MIN.y()) {
        return LOD_LEVEL::SMALL;
    } else {
        return LOD_LEVEL::MIDDLE;
    }
}

void GLVolume::update_render_colors()
{
    GLVolume::DISABLED_COLOR    = GUI::ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_Model_Disable]);
    GLVolume::NEUTRAL_COLOR     = GUI::ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_Model_Neutral]);
    GLVolume::MODEL_COLOR[0]    = GUI::ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_Modifier]);
    GLVolume::MODEL_COLOR[1]    = GUI::ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_Negtive_Volume]);
    GLVolume::MODEL_COLOR[2]    = GUI::ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_Support_Enforcer]);
    GLVolume::MODEL_COLOR[3]    = GUI::ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_Support_Blocker]);
    GLVolume::UNPRINTABLE_COLOR = GUI::ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_Model_Unprintable]);

}

void GLVolume::load_render_colors()
{
    RenderColor::colors[RenderCol_Model_Disable]    = GUI::ImGuiWrapper::to_ImVec4(GLVolume::DISABLED_COLOR);
    RenderColor::colors[RenderCol_Model_Neutral]    = GUI::ImGuiWrapper::to_ImVec4(GLVolume::NEUTRAL_COLOR);
    RenderColor::colors[RenderCol_Modifier]         = GUI::ImGuiWrapper::to_ImVec4(GLVolume::MODEL_COLOR[0]);
    RenderColor::colors[RenderCol_Negtive_Volume]   = GUI::ImGuiWrapper::to_ImVec4(GLVolume::MODEL_COLOR[1]);
    RenderColor::colors[RenderCol_Support_Enforcer] = GUI::ImGuiWrapper::to_ImVec4(GLVolume::MODEL_COLOR[2]);
    RenderColor::colors[RenderCol_Support_Blocker]   = GUI::ImGuiWrapper::to_ImVec4(GLVolume::MODEL_COLOR[3]);
    RenderColor::colors[RenderCol_Model_Unprintable] = GUI::ImGuiWrapper::to_ImVec4(GLVolume::UNPRINTABLE_COLOR);
}

GLVolume::GLVolume(float r, float g, float b, float a, bool create_index_data)
    : m_sla_shift_z(0.0)
    , m_sinking_contours(*this)
    // geometry_id == 0 -> invalid
    , geometry_id(std::pair<size_t, size_t>(0, 0))
    , extruder_id(0)
    , selected(false)
    , disabled(false)
    , printable(true)
    , visible(true)
    , is_active(true)
    , zoom_to_volumes(true)
    , shader_outside_printer_detection_enabled(false)
    , is_outside(false)
    , partly_inside(false)
    , hover(HS_None)
    , is_modifier(false)
    , is_wipe_tower(false)
    , is_extrusion_path(false)
    , force_transparent(false)
    , force_native_color(false)
    , preserve_mmuseg_colors(false)
    , force_neutral_color(false)
    , force_sinking_contours(false)
    , picking(false)
    , tverts_range(0, size_t(-1))
    , model(create_index_data)
{
    color = { r, g, b, a };
    set_render_color(color);
    mmuseg_ts = 0;
}


// BBS
float GLVolume::explosion_ratio = 1.0;
float GLVolume::last_explosion_ratio = 1.0;

void GLVolume::set_render_color()
{
    bool outside = is_outside || is_below_printbed();

    if (force_native_color || force_neutral_color) {
#ifdef ENABBLE_OUTSIDE_COLOR
        if (outside && shader_outside_printer_detection_enabled)
            set_render_color(OUTSIDE_COLOR);
        else {
#endif
            if (force_native_color)
                set_render_color(color);
            else
                set_render_color(NEUTRAL_COLOR);
#ifdef ENABLE_OUTSIDE_COLOR
        }
#endif
    }
    else {
        /* BBS
        if (hover == HS_Select)
            set_render_color(HOVER_SELECT_COLOR);
        else if (hover == HS_Deselect)
            set_render_color(HOVER_DESELECT_COLOR);
        else if (selected)
            set_render_color(outside ? SELECTED_OUTSIDE_COLOR : SELECTED_COLOR);
        else if (disabled)
        */
        if (disabled)
            set_render_color(DISABLED_COLOR);
#ifdef ENABLE_OUTSIDE_COLOR
        else if (is_outside && shader_outside_printer_detection_enabled)
            set_render_color(OUTSIDE_COLOR);
#endif
        else {
            //to make black not too hard too see
            ColorRGBA new_color = adjust_color_for_rendering(color);
            set_render_color(new_color);
        }
    }

    if (force_transparent) {
        if (color.a() < FullyTransparentMaterialThreshold) {
            render_color.a(FullTransparentModdifiedToFixAlpha);
        } else {
            render_color.a(color.a());
        }
    }

    //BBS set unprintable color
    if (!printable) {
        render_color = UNPRINTABLE_COLOR;
    }

    //BBS set invisible color
    if (!visible) {
        render_color = MODEL_HIDDEN_COL;
    }
}

ColorRGBA color_from_model_volume(const ModelVolume& model_volume)
{
    ColorRGBA color;
    if (model_volume.is_negative_volume())
        return GLVolume::MODEL_NEGTIVE_COL;
    else if (model_volume.is_modifier())
#if ENABLE_MODIFIERS_ALWAYS_TRANSPARENT
        return GLVolume::MODEL_MIDIFIER_COL;
#else
		color = { 0.2f, 1.0f, 0.2f, 1.0f };
#endif // ENABLE_MODIFIERS_ALWAYS_TRANSPARENT
    else if (model_volume.is_support_blocker())
        return GLVolume::SUPPORT_BLOCKER_COL;
    else if (model_volume.is_support_enforcer())
        return GLVolume::SUPPORT_ENFORCER_COL;
    return color;
}


#define SUPER_LARGE_FACES 500000
#define LARGE_FACES 100000
bool GLVolume::simplify_mesh(std::shared_ptr<const TriangleMesh> mesh, std::shared_ptr<GUI::GLModel> model, LOD_LEVEL lod)
{
    if (!mesh) {
        BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=task_rejected lod=" << lod_level_name(lod) << " reason=null_mesh";
        return false;
    }
    const indexed_triangle_set& _its = mesh->its;
    if (_its.indices.size() == 0 || _its.vertices.size() == 0) {
        BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=task_rejected lod=" << lod_level_name(lod)
                                   << " mesh_id=" << lod_mesh_id(mesh.get()) << " reason=empty_mesh";
        return false;
    }
    auto m_state = std::make_unique<State>();
    if (lod == LOD_LEVEL::MIDDLE) {
        m_state->config.max_error = 0.5f;
        if (_its.indices.size() > SUPER_LARGE_FACES) {
            m_state->config.max_error = 0.4f;
        } else if (_its.indices.size() > LARGE_FACES) {
            m_state->config.max_error = 0.3f;
        }
    }
    if (lod == LOD_LEVEL::SMALL) {
        m_state->config.max_error = 0.1f;
        if (_its.indices.size() > SUPER_LARGE_FACES) {
            m_state->config.max_error = 0.08f;
        } else if (_its.indices.size() > LARGE_FACES) {
            m_state->config.max_error = 0.05f;
        }
    }

    // std::mutex  m_state_mutex;
    std::thread m_worker = std::thread(
        [source_mesh = std::move(mesh), model, lod](std::unique_ptr<State> state) {
            const std::uintptr_t source_mesh_id   = lod_mesh_id(source_mesh.get());
            const auto           started_at       = std::chrono::steady_clock::now();
            const size_t         input_face_count = source_mesh->its.indices.size();
            const auto          elapsed_ms       = [&started_at]() {
                return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started_at).count();
            };
            BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=task_start lod=" << lod_level_name(lod)
                                       << " mesh_id=" << source_mesh_id << " input_faces=" << input_face_count;
            // Copy on the worker rather than blocking the GUI thread while a
            // project is still being loaded.
            auto its = std::make_unique<indexed_triangle_set>(source_mesh->its);
            // Checks that the UI thread did not request cancellation, throws if so.
            std::function<void(void)> throw_on_cancel = []() {};
            std::function<void(int)>  statusfn        = [&state](int percent) { state->progress = percent; };
            // Initialize.
            uint32_t triangle_count = 0;
            float    max_error      = std::numeric_limits<float>::max();
            {
                if (state->config.use_count)
                    triangle_count = state->config.wanted_count;
                if (!state->config.use_count)
                    max_error = state->config.max_error;
                state->progress = 0;
                state->result.reset();
                state->status = State::Status::running;
            }
            const size_t init_face_count = its->indices.size();
            try { // Start the actual calculation.
                its_quadric_edge_collapse(*its, triangle_count, &max_error, throw_on_cancel, statusfn);
            } catch (const std::exception& ex) {
                state->status = State::idle;
                BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=simplify_end lod=" << lod_level_name(lod)
                                           << " mesh_id=" << source_mesh_id
                                           << " result=exception elapsed_ms=" << elapsed_ms() << " error=" << ex.what();
                return;
            }
            if (state->status == State::Status::running) {
                // We were not cancelled, the result is valid.
                state->status = State::Status::idle;
                state->result = std::move(its);
            }
            if (state->result) {
                const size_t end_face_count = (*state->result).indices.size();
                if (init_face_count < 200 || (init_face_count < 1000 && end_face_count < init_face_count * 0.5)) {
                    BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=simplify_end lod=" << lod_level_name(lod)
                                               << " mesh_id=" << source_mesh_id
                                               << " result=rejected reason=small_mesh_guard input_faces=" << init_face_count
                                               << " output_faces=" << end_face_count << " elapsed_ms=" << elapsed_ms();
                    return;
                }
                TriangleMesh mesh(*state->result);
                float        eps        = 1.0f;
                Vec3f        origin_min = source_mesh->stats().min - Vec3f(eps, eps, eps);
                Vec3f        origin_max = source_mesh->stats().max + Vec3f(eps, eps, eps);
                if (origin_min.x() < mesh.stats().min.x() && origin_min.y() < mesh.stats().min.y() &&
                    origin_min.z() < mesh.stats().min.z() && origin_max.x() > mesh.stats().max.x() &&
                    origin_max.y() > mesh.stats().max.y() && origin_max.z() > mesh.stats().max.z()) {
                    /*if (model && model.use_count() >= 2) {
                        model->init_from(mesh);
                    }*/
                    if (wxTheApp) {
                        BOOST_LOG_TRIVIAL(warning)
                            << "[LOD_DIAG] stage=simplify_end lod=" << lod_level_name(lod) << " mesh_id=" << source_mesh_id
                            << " result=success input_faces=" << init_face_count
                            << " output_faces=" << end_face_count << " elapsed_ms=" << elapsed_ms();
                        wxTheApp->CallAfter([model, mesh, lod, source_mesh_id, init_face_count, end_face_count]() {
                            if (model && model.use_count() >= 2) {
                                model->init_from(mesh);
                                BOOST_LOG_TRIVIAL(warning)
                                    << "[LOD_DIAG] stage=model_initialized lod=" << lod_level_name(lod) << " mesh_id=" << source_mesh_id
                                    << " input_faces=" << init_face_count
                                    << " output_faces=" << end_face_count << " indices=" << model->indices_count();
                            } else {
                                BOOST_LOG_TRIVIAL(warning)
                                    << "[LOD_DIAG] stage=model_discarded lod=" << lod_level_name(lod) << " mesh_id=" << source_mesh_id
                                    << " reason=owner_released";
                            }
                        });
                    } else {
                        BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=model_discarded lod=" << lod_level_name(lod)
                                                   << " mesh_id=" << source_mesh_id << " reason=no_event_loop";
                    }
                } else {
                    state->status = State::cancelling;
                    BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=simplify_end lod=" << lod_level_name(lod)
                                               << " mesh_id=" << source_mesh_id
                                               << " result=rejected reason=invalid_bounds input_faces=" << init_face_count
                                               << " output_faces=" << end_face_count << " elapsed_ms=" << elapsed_ms();
                }
            } else {
                BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=simplify_end lod=" << lod_level_name(lod)
                                           << " mesh_id=" << source_mesh_id
                                           << " result=cancelled elapsed_ms=" << elapsed_ms();
            }
        },
        std::move(m_state));
    if (m_worker.joinable()) {
        m_worker.detach();
    }
    return true;
}

Transform3d GLVolume::world_matrix() const
{
    Transform3d m          = m_instance_transformation.get_matrix() * m_volume_transformation.get_matrix();
    Vec3d       ofs2ass    = m_offset_to_assembly * (GLVolume::explosion_ratio - 1.0);
    Vec3d       volofs2obj = m_volume_transformation.get_offset() * (GLVolume::explosion_ratio - 1.0);

    m.translation()(2) += m_sla_shift_z;
    m.translate(ofs2ass + volofs2obj);
    return m;
}

bool GLVolume::is_left_handed() const
{
    const Vec3d &m1 = m_instance_transformation.get_mirror();
    const Vec3d &m2 = m_volume_transformation.get_mirror();
    return m1.x() * m1.y() * m1.z() * m2.x() * m2.y() * m2.z() < 0.;
}

const BoundingBoxf3& GLVolume::transformed_bounding_box() const
{
    if (!m_transformed_bounding_box.has_value() || last_explosion_ratio != explosion_ratio) {
        const BoundingBoxf3& box = bounding_box();
        assert(box.defined || box.min.x() >= box.max.x() || box.min.y() >= box.max.y() || box.min.z() >= box.max.z());
        std::optional<BoundingBoxf3>* trans_box = const_cast<std::optional<BoundingBoxf3>*>(&m_transformed_bounding_box);
        *trans_box = box.transformed(world_matrix());
        last_explosion_ratio = explosion_ratio;
    }
    // return *m_transformed_bounding_box;
    return transformed_convex_hull_bounding_box();
}

const BoundingBoxf3& GLVolume::transformed_convex_hull_bounding_box() const
{
    if (!m_transformed_convex_hull_bounding_box.has_value()) {
        std::optional<BoundingBoxf3>* trans_box = const_cast<std::optional<BoundingBoxf3>*>(&m_transformed_convex_hull_bounding_box);
        *trans_box = transformed_convex_hull_bounding_box(world_matrix());
    }
    return *m_transformed_convex_hull_bounding_box;
}

BoundingBoxf3 GLVolume::transformed_convex_hull_bounding_box(const Transform3d &trafo) const
{
	return (m_convex_hull && ! m_convex_hull->empty()) ?
		m_convex_hull->transformed_bounding_box(trafo) :
        bounding_box().transformed(trafo);
}

BoundingBoxf3 GLVolume::transformed_non_sinking_bounding_box(const Transform3d& trafo) const
{
    return GUI::wxGetApp().plater()->model().objects[object_idx()]->volumes[volume_idx()]->mesh().transformed_bounding_box(trafo, 0.0);
}

const BoundingBoxf3& GLVolume::transformed_non_sinking_bounding_box() const
{
    if (!m_transformed_non_sinking_bounding_box.has_value()) {
        std::optional<BoundingBoxf3>* trans_box = const_cast<std::optional<BoundingBoxf3>*>(&m_transformed_non_sinking_bounding_box);
        const Transform3d& trafo = world_matrix();
        *trans_box = transformed_non_sinking_bounding_box(trafo);
    }
    return *m_transformed_non_sinking_bounding_box;
}

void GLVolume::set_range(double min_z, double max_z)
{
    this->tverts_range.first = 0;
    this->tverts_range.second = this->model.indices_count();

    if (!this->print_zs.empty()) {
        // The Z layer range is specified.
        // First test whether the Z span of this object is not out of (min_z, max_z) completely.
        if (this->print_zs.front() > max_z || this->print_zs.back() < min_z)
            this->tverts_range.second = 0;
        else {
            // Then find the lowest layer to be displayed.
            size_t i = 0;
            for (; i < this->print_zs.size() && this->print_zs[i] < min_z; ++i);
            if (i == this->print_zs.size())
                // This shall not happen.
                this->tverts_range.second = 0;
            else {
                // Remember start of the layer.
                this->tverts_range.first = this->offsets[i];
                // Some layers are above $min_z. Which?
                for (; i < this->print_zs.size() && this->print_zs[i] <= max_z; ++i);
                if (i < this->print_zs.size())
                    this->tverts_range.second = this->offsets[i];
            }
        }
    }
}

void GLVolume::render()
{
    if (!is_active)
        return;

    GLShaderProgram *shader = GUI::wxGetApp().get_current_shader();
    if (shader == nullptr)
        return;

    const ModelObjectPtrs& model_objects =
        m_source_model != nullptr ? m_source_model->objects : GUI::wxGetApp().model().objects;
    std::vector<ColorRGBA> colors = get_extruders_colors();

    simple_render(shader, model_objects, colors);
}

//BBS: add outline related logic
void GLVolume::render_with_outline(const Transform3d &view_model_matrix)
{
    if (!is_active)
        return;

    GLShaderProgram *shader = GUI::wxGetApp().get_current_shader();
    if (shader == nullptr)
        return;

    const ModelObjectPtrs& model_objects =
        m_source_model != nullptr ? m_source_model->objects : GUI::wxGetApp().model().objects;
    std::vector<ColorRGBA> colors = get_extruders_colors();

    glEnable(GL_STENCIL_TEST);
    glStencilMask(0xFF);
    glStencilOp(GL_KEEP, GL_REPLACE, GL_REPLACE);
    glClear(GL_STENCIL_BUFFER_BIT);
    glStencilFunc(GL_ALWAYS, 0xff, 0xFF);

    simple_render(shader, model_objects, colors);

    // 2nd. render pass: now draw slightly scaled versions of the objects, this time disabling stencil writing.
    // Because the stencil buffer is now filled with several 1s. The parts of the buffer that are 1 are not drawn, thus only drawing
    // the objects' size differences, making it look like borders.
    glStencilFunc(GL_NOTEQUAL, 0xff, 0xFF);
    glStencilMask(0x00);
    float     scale      = 1.02f;
    ColorRGBA body_color = {1.0f, 1.0f, 1.0f, 1.0f}; // red

    model.set_color(body_color);
    shader->set_uniform("is_outline", true);

    Transform3d matrix = view_model_matrix;
    matrix.scale(scale);
    shader->set_uniform("view_model_matrix", matrix);
    if (tverts_range == std::make_pair<size_t, size_t>(0, -1)) {
        model.render();
        record_lod_render(LodRenderPath::Outline, model.indices_count());
    } else {
        model.render(this->tverts_range);
        const size_t submitted_indices = tverts_range.second > tverts_range.first ? tverts_range.second - tverts_range.first : 0;
        record_lod_render(LodRenderPath::Outline, submitted_indices);
    }

    shader->set_uniform("view_model_matrix", view_model_matrix);
    shader->set_uniform("is_outline", false);

    glDisable(GL_STENCIL_TEST);
}

// BBS add render for simple case
void GLVolume::simple_render(GLShaderProgram*        shader,
                             const ModelObjectPtrs&  model_objects,
                             std::vector<ColorRGBA>& extruder_colors,
                             bool                    ban_light)
{
    if (this->is_left_handed())
        glFrontFace(GL_CW);
    glsafe(::glCullFace(GL_BACK));

    auto                      camera        = GUI::wxGetApp().plater()->get_camera();
    auto                      zoom          = camera.get_zoom();
    Transform3d               vier_mat      = camera.get_view_matrix();
    Matrix4d                  vier_proj_mat = camera.get_projection_matrix().matrix() * vier_mat.matrix();
    const std::array<int, 4>& viewport      = camera.get_viewport();

    bool color_volume = false;
    bool legacy_geometry_rebuilt = false;
    bool legacy_expansion_blocked = false;
    ModelObject* model_object = nullptr;
    ModelVolume* model_volume = nullptr;
    do {
        if ((!printable) || object_idx() >= model_objects.size())
            break;
        model_object = model_objects[object_idx()];

        if (volume_idx() >= model_object->volumes.size())
            break;
        model_volume = model_object->volumes[volume_idx()];
        // Picking and uniform overrides need only the source surface. Do not
        // expand the exact paint payload just to ignore its colors below.
        if (picking || (!preserve_mmuseg_colors && (force_native_color || force_neutral_color)) ||
            model_volume->mmu_segmentation_facets.empty())
            break;

        color_volume = true;
        const auto mesh_owner = model_volume->mesh_ptr();
        const ObjectBase::Timestamp annotation_ts = model_volume->mmu_segmentation_facets.timestamp();
        if (annotation_ts != mmuseg_ts ||
            !GUI::gpu_paint_scene_geometry_owner_matches(mmuseg_geometry, mesh_owner)) {
            const auto paint_geometry_start = std::chrono::steady_clock::now();
            log_scene_legacy_memory(*this, "cache_rebuild_before", model_volume, mmuseg_ts, mmuseg_models);
            mmuseg_models.clear();
            log_scene_legacy_memory(*this, "cache_rebuild_cleared", model_volume, mmuseg_ts, mmuseg_models);

            const MMUSegRenderCacheKey cache_key{mesh_owner.get(), annotation_ts};
            const auto cache_it = s_mmuseg_render_cache.find(cache_key);
            // A raw address may be reused after a mesh is destroyed. Shared
            // render data is valid only for the same owning mesh generation.
            bool cache_hit = cache_it != s_mmuseg_render_cache.end() &&
                GUI::gpu_paint_scene_geometry_owner_matches(cache_it->second.geometry, mesh_owner);
            std::vector<std::shared_ptr<GUI::GLModel::RenderData>> cached_render_data;
            if (cache_hit) {
                cached_render_data.reserve(cache_it->second.render_data.size());
                for (const auto& weak_data : cache_it->second.render_data) {
                    auto render_data = weak_data.lock();
                    if (!render_data) {
                        cache_hit = false;
                        cached_render_data.clear();
                        break;
                    }
                    cached_render_data.emplace_back(std::move(render_data));
                }
            }

            if (cache_hit) {
                mmuseg_models.resize(cached_render_data.size());
                for (size_t idx = 0; idx < cached_render_data.size(); ++idx)
                    mmuseg_models[idx].set_render_data(std::move(cached_render_data[idx]));
                log_scene_legacy_memory(*this, "cache_reused", model_volume, annotation_ts, mmuseg_models);
            } else {
                if (model_object->get_model() && !GUI::gpu_paint_admit_scene_legacy_expansion(
                        model_object->get_model()->id().id, *model_volume)) {
                    color_volume = false;
                    legacy_expansion_blocked = true;
                    if (auto* canvas = GUI::wxGetApp().plater()->get_current_canvas3D())
                        canvas->gpu_paint_scene_display_limited();
                    break; // Draw the existing source surface; keep the exact annotation.
                }
                std::vector<indexed_triangle_set> its_per_color;
                model_volume->mmu_segmentation_facets.get_facets(*model_volume, its_per_color);
                log_scene_legacy_memory(*this, "facets_ready", model_volume, mmuseg_ts, mmuseg_models, &its_per_color);
                mmuseg_models.resize(its_per_color.size());
                MMUSegRenderCacheValue cache_value;
                cache_value.geometry = mesh_owner;
                cache_value.render_data.reserve(its_per_color.size());
                size_t expanded_triangles = 0u;
                for (size_t idx = 0; idx < its_per_color.size(); ++idx) {
                    mmuseg_models[idx].init_from(its_per_color[idx]);
                    mmuseg_models[idx].set_render_data_share_state(true);
                    cache_value.render_data.emplace_back(mmuseg_models[idx].get_render_data());
                    expanded_triangles += its_per_color[idx].indices.size();
                    if (!its_per_color[idx].indices.empty())
                        log_scene_legacy_memory(*this, "color_cpu_ready", model_volume, mmuseg_ts, mmuseg_models, &its_per_color, int(idx));
                }
                s_mmuseg_render_cache[cache_key] = std::move(cache_value);
                log_scene_legacy_memory(*this, "all_colors_cpu_ready", model_volume, mmuseg_ts, mmuseg_models, &its_per_color);
                legacy_geometry_rebuilt = true;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_scene_legacy_geometry"
                        << " volume_id=" << model_volume->id().id
                        << " annotation_timestamp=" << annotation_ts
                        << " source_facets=" << model_volume->mesh().facets_count()
                        << " expanded_triangles=" << expanded_triangles
                        << " build_us=" << std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now() - paint_geometry_start).count();
                });
            }
            mmuseg_ts = annotation_ts;
            mmuseg_geometry = mesh_owner;
        }
    } while (0);

    if (legacy_geometry_rebuilt)
        log_scene_legacy_memory(*this, "facets_released", model_volume, mmuseg_ts, mmuseg_models);

    if (color_volume && !picking) {
        const bool use_render_color_override = !preserve_mmuseg_colors && (force_native_color || force_neutral_color);
        size_t     painted_draw_calls        = 0;
        size_t     painted_indices           = 0;

        for (int idx = 0; idx < mmuseg_models.size(); idx++) {
            GUI::GLModel& m = mmuseg_models[idx];
            if (!m.is_initialized())
                continue;

            if (shader) {
                if (use_render_color_override) {
                    m.set_color(render_color);
                } else if (idx == 0) {
                    const int extruder_id = model_volume->extruder_id();
                    if (extruder_id > 0 && size_t(extruder_id) <= extruder_colors.size()) {
                        // to make black not too hard too see
                        ColorRGBA new_color = adjust_color_for_rendering(extruder_colors[size_t(extruder_id - 1)]);
                        if (ban_light)
                            new_color[3] = (255 - (extruder_id - 1)) / 255.0f;
                        if (preserve_mmuseg_colors)
                            new_color.a(render_color.a());
                        m.set_color(new_color);
                    } else {
                        // A protected future Texture schema intentionally keeps
                        // unknown runtime assignments. Render them natively; do
                        // not truncate the model or index a shorter palette.
                        m.set_color(render_color);
                    }
                } else {
                    if (idx > 0 && size_t(idx) <= extruder_colors.size()) {
                        // to make black not too hard too see
                        ColorRGBA new_color = adjust_color_for_rendering(extruder_colors[size_t(idx - 1)]);
                        if (ban_light)
                            new_color[3] = (255 - (idx - 1)) / 255.0f;
                        if (preserve_mmuseg_colors)
                            new_color.a(render_color.a());
                        m.set_color(new_color);
                    } else {
                        m.set_color(render_color);
                    }
                }
            }
            const auto render_data = m.get_render_data();
            const bool first_upload = PaintProfiling::enabled() && render_data &&
                (render_data->vbo_id == 0u || render_data->ibo_id == 0u);
            if (first_upload)
                log_scene_legacy_memory(*this, "color_upload_before", model_volume, mmuseg_ts, mmuseg_models, nullptr, idx);
            if (tverts_range == std::make_pair<size_t, size_t>(0, -1)) {
                m.render();
                painted_indices += m.indices_count();
            } else {
                m.render(this->tverts_range);
                painted_indices += tverts_range.second > tverts_range.first ? tverts_range.second - tverts_range.first : 0;
            }
            ++painted_draw_calls;
            if (first_upload)
                log_scene_legacy_memory(*this, "color_upload_after", model_volume, mmuseg_ts, mmuseg_models, nullptr, idx);
        }
        record_lod_render(LodRenderPath::Painted, painted_indices, painted_draw_calls);
        if (auto* out = test_body_render_output) {
            out->route = "legacy_painted";
            out->submitted_indices = painted_indices; out->draw_calls = painted_draw_calls;
            out->initialized = painted_indices != 0u;
            out->legacy_cache_timestamp = mmuseg_ts;
            out->model_identity = reinterpret_cast<uintptr_t>(mmuseg_geometry.lock().get());
            out->full_range = tverts_range == std::make_pair<size_t, size_t>(0, -1);
            out->complete = out->initialized && out->full_range && model_volume &&
                mmuseg_ts == model_volume->mmu_segmentation_facets.timestamp() &&
                GUI::gpu_paint_scene_geometry_owner_matches(mmuseg_geometry, model_volume->mesh_ptr());
        }
    } else {
        m_lod_update_index++;
        if (abs(zoom - LAST_CAMERA_ZOOM_VALUE) > ZOOM_THRESHOLD || m_lod_update_index >= LOD_UPDATE_FREQUENCY) {
            m_lod_update_index     = 0;
            LAST_CAMERA_ZOOM_VALUE = zoom;
            m_cur_lod_level        = calc_volume_box_in_screen_bigger_than_threshold(transformed_bounding_box(), vier_proj_mat, viewport[2],
                                                                                     viewport[3]);
        }

        if (tverts_range == std::make_pair<size_t, size_t>(0, -1)) {
            if (m_cur_lod_level == LOD_LEVEL::SMALL && model_small && model_small->is_initialized()) {
#if 0
				if (!picking && GUI::wxGetApp().app_config->get_bool("lod_debug")) {
                    model_small->set_color(model.get_color() * 0.5f);
				} else
#endif
                {
                    model_small->set_color(model.get_color());
                }
                if (!picking)
                    record_lod_render(LodRenderPath::Small, model_small->indices_count());
                model_small->render();
                if (auto* out = test_body_render_output) {
                    out->route = "source_small"; out->model_identity = reinterpret_cast<uintptr_t>(model_small.get());
                    out->submitted_indices = model_small->indices_count(); out->draw_calls = 1u;
                    out->initialized = model_small->is_initialized(); out->full_range = true;
                    out->complete = out->initialized && out->submitted_indices != 0u;
                }
            } else if (m_cur_lod_level == LOD_LEVEL::MIDDLE && model_middle && model_middle->is_initialized()) {
#if 0
				if (!picking && GUI::wxGetApp().app_config->get_bool("lod_debug")) {
                    model_middle->set_color(model.get_color() * 0.8f);
                } else
#endif // 0
                {
                    model_middle->set_color(model.get_color());
                }
                if (!picking)
                    record_lod_render(LodRenderPath::Middle, model_middle->indices_count());
                model_middle->render();
                if (auto* out = test_body_render_output) {
                    out->route = "source_middle"; out->model_identity = reinterpret_cast<uintptr_t>(model_middle.get());
                    out->submitted_indices = model_middle->indices_count(); out->draw_calls = 1u;
                    out->initialized = model_middle->is_initialized(); out->full_range = true;
                    out->complete = out->initialized && out->submitted_indices != 0u;
                }
            } else {
                if (!picking) {
                    if (m_cur_lod_level == LOD_LEVEL::SMALL)
                        record_lod_render(LodRenderPath::SmallFallback, model.indices_count());
                    else if (m_cur_lod_level == LOD_LEVEL::MIDDLE)
                        record_lod_render(LodRenderPath::MiddleFallback, model.indices_count());
                    else
                        record_lod_render(LodRenderPath::High, model.indices_count());
                }
                model.render();
                if (auto* out = test_body_render_output) {
                    out->route = "source_high"; out->model_identity = reinterpret_cast<uintptr_t>(&model);
                    out->submitted_indices = model.indices_count(); out->draw_calls = 1u;
                    out->initialized = model.is_initialized(); out->full_range = true;
                    out->complete = out->initialized && out->submitted_indices != 0u;
                    out->source_full = out->complete && model_volume &&
                        uint64_t(model.indices_count()) == uint64_t(model_volume->mesh().facets_count()) * 3u;
                }
            }

            if (GUI::wxGetApp().plater()->is_show_wireframe() &&
                GUI::wxGetApp().plater()->get_current_canvas3D()->get_canvas_type() == GUI::GLCanvas3D::ECanvasType::CanvasView3D &&
                !picking) {
                const ColorRGBA color = model.get_color();
                model.set_color(ColorRGBA::DARK_GRAY());
                glsafe(::glLineWidth(1.0f));
                glsafe(::glPolygonMode(GL_FRONT_AND_BACK, GL_LINE));
                record_lod_render(LodRenderPath::Wireframe, model.indices_count());
                if (auto* out = test_body_render_output) { out->wireframe = true; out->complete = false; }
                model.render();
                glsafe(::glPolygonMode(GL_FRONT_AND_BACK, GL_FILL));
                model.set_color(color);
            }
        } else {
            if (!picking) {
                const size_t submitted_indices = tverts_range.second > tverts_range.first ? tverts_range.second - tverts_range.first : 0;
                record_lod_render(LodRenderPath::Range, submitted_indices);
            }
            model.render(this->tverts_range);
            if (auto* out = test_body_render_output) {
                out->route = "source_range"; out->model_identity = reinterpret_cast<uintptr_t>(&model);
                out->initialized = model.is_initialized(); out->full_range = false;
                out->complete = false;
            }
        }
    }
    if (legacy_expansion_blocked && test_body_render_output) {
        test_body_render_output->route = "source_memory_limited";
        test_body_render_output->complete = false;
    }
    if (this->is_left_handed())
        glFrontFace(GL_CCW);
}

bool GLVolume::has_surface_color_preview() const
{
    if (picking || !is_active || !printable || is_modifier || is_wipe_tower ||
        is_extrusion_path || object_idx() < 0 || volume_idx() < 0)
        return false;

    const ModelObjectPtrs& model_objects = GUI::wxGetApp().model().objects;
    if (size_t(object_idx()) >= model_objects.size() ||
        model_objects[size_t(object_idx())] == nullptr ||
        size_t(volume_idx()) >= model_objects[size_t(object_idx())]->volumes.size())
        return false;

    const ModelObject* model_object = model_objects[size_t(object_idx())];
    const ModelVolume* model_volume = model_object->volumes[size_t(volume_idx())];
    if (model_volume == nullptr)
        return false;

    // Accessors are source-kind gated. A dormant third-party texture payload
    // can therefore never masquerade as the active ImageMap authority.
    const bool supported_source =
        model_volume->surface_color_data.rgba_facets() != nullptr ||
        model_volume->surface_color_data.image_texture() != nullptr ||
        model_volume->surface_color_data.raw_atlas() != nullptr ||
        (GUI::wxGetApp().preset_bundle != nullptr &&
         active_texture_mapping_object_zone(*model_object, GUI::wxGetApp().preset_bundle->texture_mapping) != nullptr);
    const TriangleMesh* mesh = model_volume->mesh_ptr().get();
    const bool ready = supported_source && mesh != nullptr &&
        (ori_mesh == nullptr || ori_mesh == mesh) &&
        surface_color_preview_specification(*model_object, *model_volume).ready;
    if (!ready) {
        // The collection does not call render_surface_color_preview() for an
        // inactive source/zone, so release any stale strong cache owners here. The
        // ordinary no-data path only evaluates this null-state branch.
        if (surface_color_preview_mesh != nullptr) {
            surface_color_preview_model.set_render_data(
                std::make_shared<GUI::GLModel::RenderData>());
            surface_color_preview_build.reset();
            surface_texture_preview_last_result.reset();
            surface_texture_preview_last_result_signature = 0;
            surface_texture_preview_data.reset();
            surface_texture_preview_texture.reset();
            surface_texture_preview_color_build.reset();
            surface_color_preview_target_colors.reset();
            surface_color_preview_ts = 0;
            surface_color_preview_mesh = nullptr;
            surface_color_preview_signature = 0;
            surface_color_preview_is_texture = false;
            surface_texture_preview_failed = false;
        }
        surface_color_preview_region_base.reset();
        surface_color_preview_region_key.clear();
        surface_texture_preview_region_layout.reset();
        return false;
    }

    return true;
}

bool GLVolume::has_surface_texture_preview() const
{
    if (object_idx() < 0 || volume_idx() < 0)
        return false;
    const ModelObjectPtrs& model_objects = GUI::wxGetApp().model().objects;
    if (size_t(object_idx()) >= model_objects.size() ||
        model_objects[size_t(object_idx())] == nullptr ||
        size_t(volume_idx()) >= model_objects[size_t(object_idx())]->volumes.size())
        return false;
    const ModelVolume* model_volume =
        model_objects[size_t(object_idx())]->volumes[size_t(volume_idx())];
    if (model_volume == nullptr)
        return false;
    if (model_volume->surface_color_data.image_texture() != nullptr ||
        model_volume->surface_color_data.raw_atlas() != nullptr)
        return true;
    const ModelObject &object = *model_objects[size_t(object_idx())];
    const auto snapshot = surface_color_region_snapshot(*this, object, *model_volume,
        surface_color_preview_specification(object, *model_volume));
    return snapshot != nullptr && snapshot->valid() && snapshot->has_overrides();
}

void GLVolume::render_surface_color_preview(
    GLShaderProgram* shader,
    const Transform3d& view_matrix,
    const Transform3d& projection_matrix,
    const std::array<float, 2>& z_range,
    const std::array<double, 4>& clipping_plane,
    int print_volume_type,
    const std::array<float, 4>& print_volume_xy,
    const std::array<float, 2>& print_volume_z)
{
    auto clear_preview = [this]() {
        if (surface_color_preview_mesh != nullptr || surface_color_preview_model.is_initialized())
            surface_color_preview_model.set_render_data(std::make_shared<GUI::GLModel::RenderData>());
        surface_color_preview_build.reset();
        surface_texture_preview_last_result.reset();
        surface_texture_preview_last_result_signature = 0;
        surface_texture_preview_data.reset();
        surface_texture_preview_texture.reset();
        surface_texture_preview_color_build.reset();
        surface_color_preview_target_colors.reset();
        surface_color_preview_mesh = nullptr;
        surface_color_preview_ts = 0;
        surface_color_preview_signature = 0;
        surface_color_preview_is_texture = false;
        surface_texture_preview_failed = false;
        surface_color_preview_region_base.reset();
        surface_color_preview_region_key.clear();
        surface_texture_preview_region_layout.reset();
    };

    if (shader == nullptr || picking || !is_active)
        return;
    if (!printable || is_modifier || is_wipe_tower || is_extrusion_path ||
        object_idx() < 0 || volume_idx() < 0) {
        clear_preview();
        return;
    }

    const ModelObjectPtrs& model_objects = GUI::wxGetApp().model().objects;
    if (size_t(object_idx()) >= model_objects.size() || model_objects[size_t(object_idx())] == nullptr ||
        size_t(volume_idx()) >= model_objects[size_t(object_idx())]->volumes.size()) {
        clear_preview();
        return;
    }

    const ModelObject* model_object = model_objects[size_t(object_idx())];
    const ModelVolume* model_volume = model_object->volumes[size_t(volume_idx())];
    const RgbaFacetsData* facets =
        model_volume != nullptr ? model_volume->surface_color_data.rgba_facets() : nullptr;
    const RawAtlasInput *raw_atlas =
        model_volume != nullptr ? model_volume->surface_color_data.raw_atlas() : nullptr;
    std::shared_ptr<const ImageTextureData> image_texture =
        model_volume == nullptr ? nullptr :
        raw_atlas != nullptr ? raw_atlas_preview_texture(
            *raw_atlas, model_volume->surface_color_data.timestamp()) :
        model_volume->surface_color_data.image_texture_shared();
    bool use_texture = image_texture != nullptr;
    const std::shared_ptr<const TriangleMesh> mesh_shared =
        model_volume != nullptr ? model_volume->mesh_ptr() : nullptr;
    const TriangleMesh* mesh = mesh_shared.get();
    SurfaceColorPreviewSpecification specification =
        model_volume != nullptr ?
            surface_color_preview_specification(*model_object, *model_volume) :
            SurfaceColorPreviewSpecification{};
    if ((facets == nullptr && !use_texture && !specification.object_bound_target_colors) || mesh == nullptr ||
        (ori_mesh != nullptr && ori_mesh != mesh) || !specification.ready ||
        (use_texture && image_texture->triangle_uvs.size() != mesh->its.indices.size())) {
        clear_preview();
        return;
    }

    const auto region_base = surface_color_region_snapshot(*this, *model_object, *model_volume, specification);
    if (region_base != nullptr && !region_base->valid()) {
        clear_preview();
        return;
    }
    const bool use_region_atlas = region_base != nullptr && region_base->has_overrides();
    if (!use_region_atlas)
        surface_texture_preview_region_layout.reset();
    if (use_region_atlas) {
        surface_color_preview_signature_mix(specification.signature, region_base->signature());
        process_surface_color_preview_worker_events();
        surface_texture_preview_region_layout = find_or_start_surface_region_layout(
            surface_texture_preview_region_layout, mesh_shared);
        const auto state = surface_texture_preview_region_layout;
        const auto status = state != nullptr ? state->status.load(std::memory_order_acquire) :
            SurfaceTexturePreviewLayoutState::Status::Building;
        if (status == SurfaceTexturePreviewLayoutState::Status::Failed)
            return;
        if (status != SurfaceTexturePreviewLayoutState::Status::Ready || state->texture == nullptr) {
            schedule_surface_color_preview_poll();
            return;
        }
        // A private UV layout also handles shared/imported UVs and missing UV
        // coverage. The resolver still samples the untouched original source.
        image_texture = state->texture;
        use_texture = true;
    }
    const ObjectBase::Timestamp preview_ts = model_volume->surface_color_data.timestamp();
    const bool source_changed =
        preview_ts != surface_color_preview_ts ||
        mesh != surface_color_preview_mesh ||
        (!use_texture && specification.signature != surface_color_preview_signature) ||
        use_texture != surface_color_preview_is_texture ||
        (use_texture && image_texture.get() != surface_texture_preview_data.get());
    if (source_changed) {
        BOOST_LOG_TRIVIAL(warning) << "[SurfacePreview] stage=source_changed object=" << object_idx()
            << " volume=" << volume_idx() << " timestamp=" << preview_ts
            << " signature=" << specification.signature << " simulate=" << specification.simulate_result_colors;
        // GL resources are released only on this render thread. Any prior CPU
        // task owns immutable snapshots and may finish harmlessly.
        surface_color_preview_model.set_render_data(std::make_shared<GUI::GLModel::RenderData>());
        surface_color_preview_build.reset();
        surface_texture_preview_color_build.reset();
        surface_color_preview_target_colors.reset();
        surface_texture_preview_last_result.reset();
        surface_texture_preview_last_result_signature = 0;
        surface_texture_preview_texture.reset();
        surface_texture_preview_data = image_texture;
        surface_color_preview_ts = preview_ts;
        surface_color_preview_mesh = mesh;
        surface_color_preview_signature = specification.signature;
        surface_color_preview_is_texture = use_texture;
        surface_texture_preview_failed = false;
    } else if (use_texture && specification.signature != surface_color_preview_signature) {
        BOOST_LOG_TRIVIAL(warning) << "[SurfacePreview] stage=settings_changed object=" << object_idx()
            << " volume=" << volume_idx() << " signature=" << specification.signature
            << " simulate=" << specification.simulate_result_colors
            << " cached_result=" << (specification.simulate_result_colors &&
                surface_texture_preview_last_result != nullptr &&
                surface_texture_preview_last_result_signature == specification.signature);
        // Color settings invalidate only derived pixels, never the unchanged
        // mesh/UV buffers. A prior worker owns its old immutable specification.
        surface_texture_preview_color_build.reset();
        surface_color_preview_target_colors.reset();
        surface_texture_preview_texture.reset();
        surface_texture_preview_failed = false;
        surface_color_preview_signature = specification.signature;
    }

    if (specification.object_bound_target_colors && surface_color_preview_target_colors == nullptr) {
        const PresetBundle &bundle = *GUI::wxGetApp().preset_bundle;
        const auto *palette = bundle.project_config.option<ConfigOptionStrings>("filament_colour");
        if (palette != nullptr)
            surface_color_preview_target_colors = std::make_shared<TextureMappingTargetColorResolver>(
                *model_object, *model_volume, bundle.mixed_filaments, palette->values, specification.default_base_runtime_id);
        if (surface_color_preview_target_colors == nullptr || !surface_color_preview_target_colors->valid()) {
            clear_preview();
            return;
        }
    }

    if (use_texture) {
        // Also drain finished color jobs after the GPU copy is ready, releasing
        // their source snapshots and potentially large CPU rasters promptly.
        process_surface_color_preview_worker_events();
        const SurfaceTexturePreviewCacheKey cache_key{
            mesh, preview_ts, surface_texture_preview_data.get()
        };
        if (!surface_color_preview_model.is_initialized()) {
            for (auto it = s_surface_texture_preview_render_cache.begin();
                 it != s_surface_texture_preview_render_cache.end();) {
                if (it->second.expired())
                    it = s_surface_texture_preview_render_cache.erase(it);
                else
                    ++it;
            }

            const auto cache_it = s_surface_texture_preview_render_cache.find(cache_key);
            std::shared_ptr<GUI::GLModel::RenderData> cached_render_data =
                cache_it != s_surface_texture_preview_render_cache.end() ?
                    cache_it->second.lock() : nullptr;
            if (cached_render_data != nullptr) {
                surface_color_preview_model.set_render_data(std::move(cached_render_data));
                surface_color_preview_build.reset();
            } else {
                process_surface_color_preview_worker_events();

                if (surface_color_preview_build != nullptr &&
                    surface_color_preview_build->status.load(std::memory_order_acquire) ==
                        SurfaceColorPreviewBuildState::Status::Consumed) {
                    const std::shared_ptr<SurfaceColorPreviewBuildState> consumed =
                        std::move(surface_color_preview_build);
                    const auto build_it = s_surface_texture_preview_build_cache.find(cache_key);
                    if (build_it != s_surface_texture_preview_build_cache.end() &&
                        build_it->second.lock() == consumed)
                        s_surface_texture_preview_build_cache.erase(build_it);
                }

                if (surface_color_preview_build == nullptr)
                    surface_color_preview_build = find_or_start_surface_texture_preview_build(
                        cache_key, surface_texture_preview_data, mesh_shared);

                GUI::GLModel::Geometry geometry;
                if (take_surface_color_preview_geometry(surface_color_preview_build, geometry)) {
                    surface_color_preview_model.init_from(std::move(geometry));
                    surface_color_preview_model.set_render_data_share_state(true);
                    s_surface_texture_preview_render_cache[cache_key] =
                        surface_color_preview_model.get_render_data();
                } else if (surface_color_preview_build == nullptr ||
                           surface_color_preview_build->status.load(std::memory_order_acquire) ==
                               SurfaceColorPreviewBuildState::Status::Building) {
                    schedule_surface_color_preview_poll();
                }
            }
        }

        if (!surface_color_preview_model.is_initialized())
            return;
        const bool needs_target_raster = use_region_atlas ||
            (specification.object_bound_target_colors && raw_atlas == nullptr &&
             surface_texture_preview_data->image.alpha_mode == RgbaRasterAlphaMode::Straight);
        const bool needs_derived_colors = specification.simulate_result_colors || needs_target_raster;
        const SurfaceTexturePreviewColorCacheKey color_key{
            mesh, preview_ts, surface_texture_preview_data.get(),
            needs_derived_colors ? specification.signature : 0
        };
        if (!surface_texture_preview_failed) {
            // The global lookup is weak; this volume retains one result so
            // Preview off/on can reuse it without another CPU prediction.
            if (specification.simulate_result_colors &&
                surface_texture_preview_last_result_signature != specification.signature) {
                surface_texture_preview_last_result.reset();
                surface_texture_preview_last_result_signature = 0;
            }
            if (auto cached = find_cached_surface_texture_preview(color_key)) {
                surface_texture_preview_texture = std::move(cached);
                if (specification.simulate_result_colors) {
                    surface_texture_preview_last_result = surface_texture_preview_texture;
                    surface_texture_preview_last_result_signature = specification.signature;
                }
                surface_texture_preview_color_build.reset();
            } else if (needs_derived_colors) {
                if (surface_texture_preview_color_build == nullptr)
                    surface_texture_preview_color_build = find_or_start_surface_texture_color_build(
                        color_key, surface_texture_preview_data, mesh_shared, specification, raw_atlas,
                        surface_color_preview_target_colors, region_base);
                const auto state = surface_texture_preview_color_build;
                const auto status = state != nullptr ? state->status.load(std::memory_order_acquire) :
                    SurfaceTexturePreviewColorState::Status::Building;
                if (status == SurfaceTexturePreviewColorState::Status::Building ||
                    status == SurfaceTexturePreviewColorState::Status::Canceled) {
                    if (status == SurfaceTexturePreviewColorState::Status::Canceled)
                        surface_texture_preview_color_build.reset();
                    schedule_surface_color_preview_poll();
                    // A private region layout contains no source pixels. Leave
                    // the underlying mesh visible while its derived raster builds.
                    // Other layouts may show their source under a separate key.
                    if (!use_region_atlas && surface_texture_preview_texture == nullptr) {
                        const SurfaceTexturePreviewColorCacheKey source_key{
                            mesh, preview_ts, surface_texture_preview_data.get(), 0
                        };
                        surface_texture_preview_texture = find_or_upload_surface_texture_preview(
                            source_key, surface_texture_preview_data->image,
                            surface_texture_preview_data->sampling);
                    }
                } else {
                    std::shared_ptr<GUI::GLTexture> simulated;
                    if (status == SurfaceTexturePreviewColorState::Status::Ready && state->image != nullptr)
                        simulated = find_or_upload_surface_texture_preview(
                            color_key, *state->image, surface_texture_preview_data->sampling);
                    surface_texture_preview_failed = simulated == nullptr;
                    surface_texture_preview_texture = std::move(simulated);
                    surface_texture_preview_last_result = surface_texture_preview_texture;
                    surface_texture_preview_last_result_signature = surface_texture_preview_texture != nullptr ?
                        specification.signature : 0;
                    surface_texture_preview_color_build.reset();
                    // Ready can be published just before the finalizer arrives.
                    schedule_surface_color_preview_poll();
                }
            } else {
                surface_texture_preview_texture = find_or_upload_surface_texture_preview(
                    color_key, surface_texture_preview_data->image, surface_texture_preview_data->sampling);
                surface_texture_preview_failed = surface_texture_preview_texture == nullptr;
            }
        }
        if (!use_region_atlas && raw_atlas != nullptr && surface_texture_preview_failed &&
            surface_texture_preview_texture == nullptr) {
            // Keep the control atlas visible if its predicted raster fails.
            const SurfaceTexturePreviewColorCacheKey source_key{
                mesh, preview_ts, surface_texture_preview_data.get(), 0
            };
            surface_texture_preview_texture = find_or_upload_surface_texture_preview(
                source_key, surface_texture_preview_data->image,
                surface_texture_preview_data->sampling);
        }
        if (surface_texture_preview_texture == nullptr)
            return;
    } else {
        const SurfaceColorPreviewRenderCacheKey cache_key{
            mesh, preview_ts, specification.signature
        };
        if (!surface_color_preview_model.is_initialized()) {
            for (auto it = s_surface_color_preview_render_cache.begin();
                 it != s_surface_color_preview_render_cache.end();) {
                if (it->second.expired())
                    it = s_surface_color_preview_render_cache.erase(it);
                else
                    ++it;
            }

            const auto cache_it = s_surface_color_preview_render_cache.find(cache_key);
            std::shared_ptr<GUI::GLModel::RenderData> cached_render_data =
                cache_it != s_surface_color_preview_render_cache.end() ? cache_it->second.lock() : nullptr;
            if (cached_render_data != nullptr) {
                surface_color_preview_model.set_render_data(std::move(cached_render_data));
                surface_color_preview_build.reset();
            } else {
                // Finalizers only release completed job captures. Pumping them here
                // keeps every BoostThreadWorker lane reusable without a wx callback
                // from the background thread.
                process_surface_color_preview_worker_events();

                if (surface_color_preview_build != nullptr &&
                    surface_color_preview_build->status.load(std::memory_order_acquire) ==
                        SurfaceColorPreviewBuildState::Status::Consumed) {
                    // The first consumer may have gone away before this shared
                    // instance adopted its RenderData. Rebuild instead of staying blank.
                    const std::shared_ptr<SurfaceColorPreviewBuildState> consumed =
                        std::move(surface_color_preview_build);
                    const auto build_it = s_surface_color_preview_build_cache.find(cache_key);
                    if (build_it != s_surface_color_preview_build_cache.end() &&
                        build_it->second.lock() == consumed)
                        s_surface_color_preview_build_cache.erase(build_it);
                }

                if (surface_color_preview_build == nullptr)
                    surface_color_preview_build = find_or_start_surface_color_preview_build(
                        cache_key, facets, mesh_shared, specification, surface_color_preview_target_colors);

                GUI::GLModel::Geometry geometry;
                if (take_surface_color_preview_geometry(surface_color_preview_build, geometry)) {
                    // Timestamp and mesh identity were checked above on this same UI
                    // turn; stale worker results never reach GL initialization.
                    surface_color_preview_model.init_from(std::move(geometry));
                    surface_color_preview_model.set_render_data_share_state(true);
                    s_surface_color_preview_render_cache[cache_key] =
                        surface_color_preview_model.get_render_data();
                } else if (surface_color_preview_build == nullptr ||
                           surface_color_preview_build->status.load(std::memory_order_acquire) ==
                               SurfaceColorPreviewBuildState::Status::Building) {
                    // No lane / worker startup is retryable. A submitted build is
                    // polled at a bounded cadence. Failed data is intentionally not
                    // scheduled again until its cache key changes.
                    schedule_surface_color_preview_poll();
                }
            }
        }

        if (!surface_color_preview_model.is_initialized())
            return;
    }

    if (this->is_left_handed())
        glFrontFace(GL_CW);
    glsafe(::glCullFace(GL_BACK));

    const Transform3d model_matrix = world_matrix();
    const Matrix3d world_normal_matrix =
        model_matrix.matrix().block(0, 0, 3, 3).inverse().transpose();
    const Matrix3d view_normal_matrix =
        view_matrix.matrix().block(0, 0, 3, 3) * world_normal_matrix;
    const std::array<float, 2> padded_z_range = {
        z_range[0] - 2.f * kSurfaceColorPreviewOffset,
        z_range[1] + 2.f * kSurfaceColorPreviewOffset
    };
    const std::array<float, 4> clipping_plane_f = {
        float(clipping_plane[0]), float(clipping_plane[1]),
        float(clipping_plane[2]), float(clipping_plane[3])
    };

    shader->set_uniform("view_model_matrix", view_matrix * model_matrix);
    shader->set_uniform("projection_matrix", projection_matrix);
    shader->set_uniform("view_normal_matrix", view_normal_matrix);
    shader->set_uniform("volume_world_matrix", model_matrix);
    shader->set_uniform("z_range", padded_z_range);
    shader->set_uniform("clipping_plane", clipping_plane_f);
    shader->set_uniform("print_volume.type", print_volume_type);
    shader->set_uniform("print_volume.xy_data", print_volume_xy);
    shader->set_uniform("print_volume.z_data", print_volume_z);

    surface_color_preview_model.set_color(ColorRGBA(1.f, 1.f, 1.f, 1.f));
    if (use_texture) {
        // Classify the existing per-face normals in print space on each draw,
        // so rotated instances can continue sharing the same local UV geometry.
        shader->set_uniform("world_normal_matrix", world_normal_matrix);
        const ImageTextureData &texture_data = *surface_texture_preview_data;
        if (texture_data.image.alpha_mode == RgbaRasterAlphaMode::Straight) {
            glsafe(::glEnable(GL_BLEND));
            glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        } else {
            glsafe(::glDisable(GL_BLEND));
        }

        shader->set_uniform("surface_texture", 0);
        // RgbaRaster storage row zero is the image top, while raw OpenGL row
        // zero is sampled at v=0. TopLeft is direct; BottomLeft uses 1-v in
        // the shader. Producer texel-center UVs then follow GL normalization.
        shader->set_uniform("surface_texture_uv_origin",
            static_cast<int>(texture_data.sampling.uv_origin));
        shader->set_uniform("surface_texture_alpha_mode",
            static_cast<int>(texture_data.image.alpha_mode));
        const SurfaceTexturePreviewBindingState binding =
            bind_surface_texture_preview(surface_texture_preview_texture->get_id());
        // The GLSL 1.10 path cannot use centroid interpolation. Avoid UV
        // extrapolation beyond a thin triangle only for this textured draw.
        const bool restore_legacy_multisampling =
            !GUI::wxGetApp().is_gl_version_greater_or_equal_to(3, 1) &&
            ::glIsEnabled(GL_MULTISAMPLE) == GL_TRUE;
        ScopeGuard multisample_guard([restore_legacy_multisampling]() {
            if (restore_legacy_multisampling)
                glsafe(::glEnable(GL_MULTISAMPLE));
        });
        if (restore_legacy_multisampling)
            glsafe(::glDisable(GL_MULTISAMPLE));
        surface_color_preview_model.render();
        restore_surface_texture_preview_binding(binding);
    } else {
        // Prepare uses an opaque simulated surface. Projection-edit opacity belongs
        // only to the separate draft overlay and must not tint committed result colors.
        glsafe(::glDisable(GL_BLEND));
        surface_color_preview_model.render();
    }

    if (this->is_left_handed())
        glFrontFace(GL_CCW);
}

void GLVolume::setup_instance_offsets(const std::vector<Vec3f>& instances_offsets)
{
    // Keep the same local-space offsets on the CPU for camera clipping bounds.
    m_volume_preview_offsets = instances_offsets;
    if (GUI::wxGetApp().is_gl_version_greater_or_equal_to(3, 3)) {
        model.send_instance_data_to_gpu(instances_offsets);
    }
}

BoundingBoxf3 GLVolume::clone_preview_bounding_box() const
{
    BoundingBoxf3 result;
    if (m_volume_preview_offsets.empty() || !bounding_box().defined)
        return result;

    const Transform3d matrix = world_matrix();
    const BoundingBoxf3 source_box = bounding_box().transformed(matrix);
    for (const Vec3f& offset : m_volume_preview_offsets) {
        BoundingBoxf3 clone_box = source_box;
        // The shaders transform (vertex + offset); apply the linear part to
        // the offset so rotation, scale and mirroring match the rendered copy.
        clone_box.translate(matrix.linear() * offset.cast<double>());
        result.merge(clone_box);
    }
    return result;
}

//used in the object clone operartion for rendering the ready clone shell preview
void GLVolume::render_instanced(int type)
{

    if (type == int(GLVolumeCollection::ERenderType::Transparent)) {
        glsafe(::glEnable(GL_BLEND));
        glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
    }

    model.render_instanced_ex();

    if (type == int(GLVolumeCollection::ERenderType::Transparent))
        glsafe(::glDisable(GL_BLEND));

}

void GLVolume::render_clone_single(int type)
{
    if (type == int(GLVolumeCollection::ERenderType::Transparent)) {
        glsafe(::glEnable(GL_BLEND));
        glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
    }

    for(const Vec3f& single_offset : m_volume_preview_offsets) {
        model.render_single(single_offset);
    }

    if (type == int(GLVolumeCollection::ERenderType::Transparent))
        glsafe(::glDisable(GL_BLEND));
}

void GLVolume::release_instance_data()
{
    model.release_instance_data_from_gpu();
    m_volume_preview_offsets.clear();
}

bool GLVolume::is_sla_support() const { return this->composite_id.volume_id == -int(slaposSupportTree); }
bool GLVolume::is_sla_pad() const { return this->composite_id.volume_id == -int(slaposPad); }

bool GLVolume::is_sinking() const
{
    if (is_modifier || GUI::wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology() == ptSLA)
        return false;
    const BoundingBoxf3& box = transformed_convex_hull_bounding_box();
    return box.min.z() < SINKING_Z_THRESHOLD && box.max.z() >= SINKING_Z_THRESHOLD;
}

bool GLVolume::is_below_printbed() const
{
    return transformed_convex_hull_bounding_box().max.z() < 0.0;
}

void GLVolume::render_sinking_contours()
{
    m_sinking_contours.render();
}

GLWipeTowerVolume::GLWipeTowerVolume(const std::vector<ColorRGBA>& colors)
    : GLVolume()
{
    m_colors = colors;
}

void GLWipeTowerVolume::render()
{
    if (!is_active)
        return;

    if (m_colors.size() == 0 || m_colors.size() != model_per_colors.size())
        return;

    if (this->is_left_handed())
        glFrontFace(GL_CW);
    glsafe(::glCullFace(GL_BACK));

    for (int i = 0; i < m_colors.size(); i++) {
        if (!picking) {
            ColorRGBA new_color = adjust_color_for_rendering(m_colors[i]);
            this->model_per_colors[i].set_color(new_color);
        } else {
            this->model_per_colors[i].set_color(model.get_color());
        }
        this->model_per_colors[i].render();
    }
    
    if (this->is_left_handed())
        glFrontFace(GL_CCW);
}

bool GLWipeTowerVolume::IsTransparent() { 
    for (size_t i = 0; i < m_colors.size(); i++) {
        if (m_colors[i].is_transparent()) { 
            return true;
        }
    }
    return false; 
}

std::map<const TriangleMesh*, std::set<GLVolume*>> GLVolumeCollection::g_mesh_volumes;
void GLVolumeCollection::apply_custom_gcode(GLShaderProgram* shader, const CustomGCode::Info& gcode_info, const std::vector<std::string>& filament_std_colors)
{
    shader->set_uniform("layersCount", 0);
    if (gcode_info.gcodes.empty())
        return;

    auto hex_to_float = [](const std::string& hex_str) {
        std::stringstream ss;
        ss << std::hex << hex_str;
        int result;
        ss >> result;
        return result / 255.0;
    };
    std::vector<ColorRGBA> colors;
    for (const std::string& color_str : filament_std_colors) {
        ColorRGBA color;
        color[0] = hex_to_float(color_str.substr(1, 2));
        color[1] = hex_to_float(color_str.substr(3, 2));
        color[2] = hex_to_float(color_str.substr(5, 2));
        color[3] = 1.0;
        colors.push_back(color);
    }

    GLVolumeCollection::apply_custom_gcode(shader, gcode_info, colors);
}

void GLVolumeCollection::apply_custom_gcode(GLShaderProgram* shader, const CustomGCode::Info& gcode_info, const std::vector<ColorRGBA>& filament_colors)
{
    shader->set_uniform("layersCount", 0);
    if (gcode_info.gcodes.empty())
        return;

    // specificColorLayers[256] is shared by preview and thumbnail shaders.
    constexpr size_t max_color_layers = 256;
    std::vector<float> data;
    for (const auto& item : gcode_info.gcodes) {
        int extruder = item.extruder - 1;
        if (extruder >= filament_colors.size() || extruder < 0 || CustomGCode::PausePrint == item.type || CustomGCode::Custom == item.type)
            continue;

        ColorRGBA color = filament_colors[extruder];
        data.push_back(color[0]); // r
        data.push_back(color[1]); // g
        data.push_back(color[2]); // b
        data.push_back(item.print_z);
        if (data.size() == 4 * max_color_layers)
            break;
    }

    int count = data.size() / 4;
    int id    = shader->get_uniform_location("specificColorLayers");
    if (id >= 0)
        glsafe(::glUniform4fv(id, count, static_cast<const GLfloat*>(data.data())));
    shader->set_uniform("layersCount", count);

}

std::vector<int> GLVolumeCollection::load_object(
    const ModelObject       *model_object,
    int                      obj_idx,
    const std::vector<int>  &instance_idxs,
    const std::string       &color_by,
    bool 					 opengl_initialized,
    bool                    lod_enabled)
{
    std::vector<int> volumes_idx;
    for (int volume_idx = 0; volume_idx < int(model_object->volumes.size()); ++volume_idx)
        for (int instance_idx : instance_idxs)
            volumes_idx.emplace_back(this->GLVolumeCollection::load_object_volume(model_object, obj_idx, volume_idx, instance_idx, color_by, opengl_initialized, false, lod_enabled));
    return volumes_idx;
}

int GLVolumeCollection::load_object_volume(
    const ModelObject   *model_object,
    int                  obj_idx,
    int                  volume_idx,
    int                  instance_idx,
    const std::string   &color_by,
    bool 				 opengl_initialized,
    bool                 in_assemble_view,
    bool                 use_loaded_id,
    bool                 lod_enabled)
{
    const ModelVolume   *model_volume = model_object->volumes[volume_idx];
    const int            extruder_id  = model_volume->extruder_id();
    const ModelInstance *instance 	  = model_object->instances[instance_idx];
    const TriangleMesh&  mesh         = model_volume->mesh();
    auto color = GLVolume::MODEL_COLOR[((color_by == "volume") ? volume_idx : obj_idx) % 4];
    color.a(model_volume->is_model_part() ? 0.7f : 0.4f);

    //
    const TriangleMesh* mesh_ptr = model_volume->mesh_ptr().get();
    GLVolume* exist_volume = nullptr;
    auto itr = g_mesh_volumes.find(mesh_ptr);
    if (itr != g_mesh_volumes.end()) {
        std::set<GLVolume*> volume_arr = itr->second;
        if (!volume_arr.empty()) {
            exist_volume = *(volume_arr.begin());
        }
    }

    GLVolume* new_volume = nullptr;
    if (exist_volume!=nullptr) {//Reuse vertex data when the mesh is the same.
        new_volume = new GLVolume(color[0], color[1], color[2], color[3], false);
        new_volume->model.set_render_data(exist_volume->model.get_render_data());
		
		new_volume->model_small = exist_volume->model_small;
        new_volume->model_middle = exist_volume->model_middle;

        g_mesh_volumes[mesh_ptr].emplace(new_volume);
    }
    else {
        new_volume = new GLVolume(color[0], color[1], color[2], color[3]);
        std::set<GLVolume*> volume_arr{new_volume};
        g_mesh_volumes.emplace(mesh_ptr, std::move(volume_arr));
    }

    new_volume->ori_mesh = mesh_ptr;
    new_volume->model.set_render_data_share_state(true);
    this->volumes.emplace_back(new_volume);

    GLVolume& v = *this->volumes.back();
    v.set_source_model(model_object->get_model());
    v.set_color(color_from_model_volume(*model_volume));
    v.name = model_volume->name;

#if ENABLE_SMOOTH_NORMALS
    v.model.init_from(mesh, true);
#else
    if (!v.model.is_initialized()) {
        // colorful volume can't enable LOD
        if (lod_enabled && model_volume->mmu_segmentation_facets.empty()) {
            // Enable LOD based on current conditions
            size_t avail = Slic3r::available_physical_memory();
            size_t total = Slic3r::total_physical_memory();

            // size_t mem_size = mesh.memsize();
            size_t face_size = mesh.its.indices.size();
            // Estimate memory usage
            float estimate_mem = 0.6909f * face_size / 1000 * 1024 * 1024;

            bool mem_enouge = (avail > 0 && total > 0 && (avail - estimate_mem) / total > 0.2f);
            if (mem_enouge) {
                if (!v.model_middle)
                    v.model_middle = std::make_shared<GUI::GLModel>();
                if (!v.model_small)
                    v.model_small = std::make_shared<GUI::GLModel>();

                auto mesh_shared = model_volume->mesh_ptr();
                auto middle      = v.model_middle;
                auto small_model = v.model_small;
                BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=schedule mesh_id=" << lod_mesh_id(mesh_ptr)
                                           << " object_idx=" << obj_idx << " volume_idx=" << volume_idx << " faces=" << face_size
                                           << " available_mb=" << static_cast<double>(avail) / (1024.0 * 1024.0)
                                           << " total_mb=" << static_cast<double>(total) / (1024.0 * 1024.0)
                                           << " estimated_mb=" << static_cast<double>(estimate_mem) / (1024.0 * 1024.0);
                auto start_lod = [mesh_shared = std::move(mesh_shared), middle = std::move(middle), small_model = std::move(small_model)]() {
                    GLVolume::simplify_mesh(mesh_shared, middle, LOD_LEVEL::MIDDLE);
                    GLVolume::simplify_mesh(mesh_shared, small_model, LOD_LEVEL::SMALL);
                };
                // Finish the modal import before starting optional LOD work.
                // Mesh copies and simplification then happen on workers.
                if (wxTheApp)
                    wxTheApp->CallAfter(std::move(start_lod));
                else
                    start_lod();
            } else {
                BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=skip mesh_id=" << lod_mesh_id(mesh_ptr)
                                           << " object_idx=" << obj_idx << " volume_idx=" << volume_idx
                                           << " reason=memory faces=" << face_size
                                           << " available_mb=" << static_cast<double>(avail) / (1024.0 * 1024.0)
                                           << " total_mb=" << static_cast<double>(total) / (1024.0 * 1024.0)
                                           << " estimated_mb=" << static_cast<double>(estimate_mem) / (1024.0 * 1024.0);
            }
        } else if (lod_enabled) {
            BOOST_LOG_TRIVIAL(warning) << "[LOD_DIAG] stage=skip mesh_id=" << lod_mesh_id(mesh_ptr) << " object_idx=" << obj_idx
                                       << " volume_idx=" << volume_idx << " reason=painted";
        }
        v.model.init_from(*mesh_ptr);
    }
    if (exist_volume != nullptr) {
        v.mesh_raycaster = exist_volume->mesh_raycaster;
    } else {
        v.mesh_raycaster = std::make_shared<GUI::MeshRaycaster>(model_volume->mesh_ptr());
    }

#endif // ENABLE_SMOOTH_NORMALS
    v.composite_id = GLVolume::CompositeID(obj_idx, volume_idx, instance_idx);

    if (model_volume->is_model_part()) {
        // GLVolume will reference a convex hull from model_volume!
        v.set_convex_hull(model_volume->get_convex_hull_shared_ptr());
        if (extruder_id != -1)
            v.extruder_id = extruder_id;
    }
    v.is_modifier = !model_volume->is_model_part();
    v.shader_outside_printer_detection_enabled = model_volume->is_model_part();
    if (in_assemble_view) {
        // Assembly step highlighting may force a native/neutral render color.
        // Preserve MMU-painted RGB values and apply only that state's alpha.
        v.preserve_mmuseg_colors = true;
        v.set_instance_transformation(instance->get_assemble_transformation());
        v.set_offset_to_assembly(instance->get_offset_to_assembly());
        // BBS: in the assembly view the per-volume assemble transformation contributes
        // to the world pose, so it has to be used for the volume transform as well.
        // Using the prepare-side transform would place the volume at the wrong spot.
        v.set_volume_transformation(model_volume->get_assemble_transformation());
    }
    else {
        v.set_instance_transformation(instance->get_transformation());
        v.set_volume_transformation(model_volume->get_transformation());
    }
    //use object's instance id
    if (use_loaded_id && (instance->loaded_id > 0))
        v.model_object_ID = instance->loaded_id;
    else
        v.model_object_ID = instance->id().id;

    return int(this->volumes.size() - 1);
}

// Load SLA auxiliary GLVolumes (for support trees or pad).
// This function produces volumes for multiple instances in a single shot,
// as some object specific mesh conversions may be expensive.
void GLVolumeCollection::load_object_auxiliary(
    const SLAPrintObject* print_object,
    int                             obj_idx,
    // pairs of <instance_idx, print_instance_idx>
    const std::vector<std::pair<size_t, size_t>>& instances,
    SLAPrintObjectStep              milestone,
    // Timestamp of the last change of the milestone
    size_t                          timestamp)
{
    assert(print_object->is_step_done(milestone));
    Transform3d  mesh_trafo_inv = print_object->trafo().inverse();
    // Get the support mesh.
    TriangleMesh mesh = print_object->get_mesh(milestone);
    mesh.transform(mesh_trafo_inv);
    // Convex hull is required for out of print bed detection.
    TriangleMesh convex_hull = mesh.convex_hull_3d();
    for (const std::pair<size_t, size_t>& instance_idx : instances) {
        const ModelInstance& model_instance = *print_object->model_object()->instances[instance_idx.first];
        this->volumes.emplace_back(new GLVolume((milestone == slaposPad) ? GLVolume::SLA_PAD_COLOR : GLVolume::SLA_SUPPORT_COLOR));
        GLVolume& v = *this->volumes.back();
#if ENABLE_SMOOTH_NORMALS
        v.model.init_from(mesh, true);
#else
        v.model.init_from(mesh);
        v.model.set_color((milestone == slaposPad) ? GLVolume::SLA_PAD_COLOR : GLVolume::SLA_SUPPORT_COLOR);
        v.mesh_raycaster = std::make_shared<GUI::MeshRaycaster>(std::make_shared<const TriangleMesh>(mesh));
#endif // ENABLE_SMOOTH_NORMALS
        v.composite_id = GLVolume::CompositeID(obj_idx, -int(milestone), (int)instance_idx.first);
        v.geometry_id = std::pair<size_t, size_t>(timestamp, model_instance.id().id);
        // Create a copy of the convex hull mesh for each instance. Use a move operator on the last instance.
        if (&instance_idx == &instances.back())
            v.set_convex_hull(std::move(convex_hull));
        else
            v.set_convex_hull(convex_hull);
        v.is_modifier = false;
        v.shader_outside_printer_detection_enabled = (milestone == slaposSupportTree);
        v.set_instance_transformation(model_instance.get_transformation());
        // Leave the volume transformation at identity.
        // v.set_volume_transformation(model_volume->get_transformation());
    }
}

int GLVolumeCollection::load_wipe_tower_preview(
    int obj_idx, float pos_x, float pos_y, const WipeTowerPreview& preview, float rotation_angle)
{
    if (preview.tower_mesh.empty())
        return int(this->volumes.size() - 1);
    const int plate_idx = obj_idx - 1000;
    const auto extruder_colors = get_extruders_colors();
    const auto plate_extruders = GUI::wxGetApp().plater()->get_partplate_list().get_plate(plate_idx)->get_potential_physical_extruders(true);
    if (extruder_colors.empty())
        return int(this->volumes.size() - 1);
    const int first_tool = plate_extruders.empty() ? 1 : plate_extruders.front();
    ColorRGBA color = extruder_colors[first_tool > 0 && size_t(first_tool) <= extruder_colors.size() ? first_tool - 1 : 0];
    color.a(0.66f);
    TriangleMesh mesh = preview.tower_mesh;
    mesh.merge(preview.brim_mesh);
    volumes.emplace_back(new GLWipeTowerVolume({color}));
    GLWipeTowerVolume& v = *static_cast<GLWipeTowerVolume*>(volumes.back());
    v.model_per_colors.resize(1);
    v.model_per_colors.front().init_from(mesh);
    v.model.init_from(mesh);
    v.mesh_raycaster = std::make_shared<GUI::MeshRaycaster>(std::make_shared<const TriangleMesh>(mesh));
    v.set_convex_hull(mesh.convex_hull_3d());
    v.set_volume_offset(Vec3d(pos_x, pos_y, 0.));
    v.set_volume_rotation(Vec3d(0., 0., Geometry::deg2rad(rotation_angle)));
    v.composite_id = GLVolume::CompositeID(obj_idx, 0, 0);
    v.geometry_id.first = 0;
    v.geometry_id.second = wipe_tower_instance_id().id + plate_idx;
    v.is_wipe_tower = true;
    v.shader_outside_printer_detection_enabled = true;
    return int(volumes.size() - 1);
}

int GLVolumeCollection::load_real_wipe_tower_preview(int                 obj_idx,
                                                     float               pos_x,
                                                     float               pos_y,
                                                     const TriangleMesh& wt_mesh,
                                                     const TriangleMesh& brim_mesh,
                                                     bool                render_brim,
                                                     float               rotation_angle,
                                                     bool                size_unknown,
                                                     bool                opengl_initialized)
{
    int plate_idx = obj_idx - 1000;
    if (wt_mesh.its.vertices.empty())
        return int(this->volumes.size() - 1);

    std::vector<ColorRGBA> extruder_colors = get_extruders_colors();
    GUI::PartPlateList&    ppl             = GUI::wxGetApp().plater()->get_partplate_list();
    std::vector<int>       plate_extruders = ppl.get_plate(plate_idx)->get_used_extruders();
    if (plate_extruders.empty())
        plate_extruders = ppl.get_plate(plate_idx)->get_potential_physical_extruders(true);
    std::vector<ColorRGBA> colors;
    if (!plate_extruders.empty() && !extruder_colors.empty()) {
        int extruder_id = plate_extruders.front();
        if (extruder_id > 0 && extruder_id <= extruder_colors.size())
            colors.push_back(extruder_colors[extruder_id - 1]);
        else
            colors.push_back(extruder_colors[0]);
    }
    if (colors.empty())
        return int(this->volumes.size() - 1);
    volumes.emplace_back(new GLWipeTowerVolume(colors));
    GLWipeTowerVolume& v    = *dynamic_cast<GLWipeTowerVolume*>(volumes.back());
    auto               mesh = wt_mesh;
    if (render_brim) {
        mesh.merge(brim_mesh);
    }
    if (!colors.empty()) {
        v.model_per_colors.resize(1);
        v.model_per_colors[0].init_from(mesh);
        // v.model_per_colors[0].finalize_geometry(opengl_initialized);
    }
    TriangleMesh wipe_tower_shell = mesh.convex_hull_3d();
    v.model.init_from(wipe_tower_shell);
    v.mesh_raycaster = std::make_unique<GUI::MeshRaycaster>(std::make_shared<const TriangleMesh>(wipe_tower_shell));
    // v.indexed_vertex_array->finalize_geometry(opengl_initialized);
    v.set_convex_hull(wipe_tower_shell);
    v.set_volume_offset(Vec3d(pos_x, pos_y, 0.0));
    v.set_volume_rotation(Vec3d(0., 0., (M_PI / 180.) * rotation_angle));
    v.composite_id                             = GLVolume::CompositeID(obj_idx, 0, 0);
    v.geometry_id.first                        = 0;
    v.geometry_id.second                       = wipe_tower_instance_id().id + (obj_idx - 1000);
    v.is_wipe_tower                            = true;
    v.is_sliced                                 = true;
    v.shader_outside_printer_detection_enabled = !size_unknown;
    return int(volumes.size() - 1);
}


GLVolume* GLVolumeCollection::new_toolpath_volume(const ColorRGBA& rgba)
{
    GLVolume* out = new_nontoolpath_volume(rgba);
    out->is_extrusion_path = true;
    return out;
}

GLVolume* GLVolumeCollection::new_nontoolpath_volume(const ColorRGBA& rgba)
{
    GLVolume* out = new GLVolume(rgba);
    out->is_extrusion_path = false;
    this->volumes.emplace_back(out);
    return out;
}

GLVolumeWithIdAndZList volumes_to_render(const GLVolumePtrs& volumes, GLVolumeCollection::ERenderType type, const Transform3d& view_matrix, std::function<bool(const GLVolume&)> filter_func)
{
    GLVolumeWithIdAndZList list;
    list.reserve(volumes.size());

    for (unsigned int i = 0; i < (unsigned int)volumes.size(); ++i) {
        GLVolume* volume = volumes[i];
        bool is_transparent = volume->render_color.is_transparent();
        auto tempGlwipeTowerVolume = dynamic_cast<GLWipeTowerVolume *>(volume);
        if (tempGlwipeTowerVolume) { 
            is_transparent = tempGlwipeTowerVolume->IsTransparent();
        }
        if (((type == GLVolumeCollection::ERenderType::Opaque && !is_transparent) || 
            (type == GLVolumeCollection::ERenderType::Transparent && is_transparent) ||
             type == GLVolumeCollection::ERenderType::All) &&
            (! filter_func || filter_func(*volume)))
            list.emplace_back(std::make_pair(volume, std::make_pair(i, 0.0)));
    }

    if (type == GLVolumeCollection::ERenderType::Transparent && list.size() > 1) {
        for (GLVolumeWithIdAndZ& volume : list) {
            volume.second.second = volume.first->bounding_box().transformed(view_matrix * volume.first->world_matrix()).max(2);
        }

        std::sort(list.begin(), list.end(),
            [](const GLVolumeWithIdAndZ& v1, const GLVolumeWithIdAndZ& v2) -> bool { return v1.second.second < v2.second.second; }
        );
    }
    else if (type == GLVolumeCollection::ERenderType::Opaque && list.size() > 1) {
        std::sort(list.begin(), list.end(),
            [](const GLVolumeWithIdAndZ& v1, const GLVolumeWithIdAndZ& v2) -> bool { return v1.first->selected && !v2.first->selected; }
        );
    }

    return list;
}

int GLVolumeCollection::get_selection_support_threshold_angle(bool &enable_support) const
{
    const DynamicPrintConfig& glb_cfg        = GUI::wxGetApp().preset_bundle->prints.get_edited_preset().config;
    enable_support =  glb_cfg.opt_bool("enable_support");
    int support_threshold_angle =  glb_cfg.opt_int("support_threshold_angle");
    return  support_threshold_angle ;
}

void GLVolumeCollection::set_suppressed_surface_color_previews(
    std::set<std::pair<size_t, size_t>> identities)
{
    m_suppressed_surface_color_previews = std::move(identities);
}

void GLVolumeCollection::clear_suppressed_surface_color_previews()
{
    m_suppressed_surface_color_previews.clear();
}

// BBS: add outline drawing logic
void GLVolumeCollection::render_surface_color_previews(
    ERenderType type,
    const Transform3d& view_matrix,
    const Transform3d& projection_matrix,
    std::function<bool(const GLVolume&)> filter_func) const
{
    // Evaluate the caller's filter exactly once: public filters are not required
    // to be side-effect free. Classify first so the ImageTexture shader remains
    // completely uncreated when there is no active ImageTexture authority.
    std::set<const GLVolume*> preview_candidates;
    std::set<const GLVolume*> texture_candidates;
    bool needs_facet_shader = false;
    bool needs_texture_shader = false;
    for (GLVolume* volume : volumes) {
        if (volume != nullptr && volume->has_surface_color_preview() &&
            m_suppressed_surface_color_previews.find(volume->geometry_id) ==
                m_suppressed_surface_color_previews.end() &&
            (!filter_func || filter_func(*volume))) {
            volume->set_render_color();
            preview_candidates.emplace(volume);
            if (volume->has_surface_texture_preview()) {
                texture_candidates.emplace(volume);
                needs_texture_shader = true;
            } else {
                needs_facet_shader = true;
            }
        }
    }
    if (preview_candidates.empty())
        return;

    const auto preview_filter = [&preview_candidates](const GLVolume& volume) {
        return preview_candidates.find(&volume) != preview_candidates.end();
    };
    GLVolumeWithIdAndZList to_render =
        volumes_to_render(volumes, type, view_matrix, preview_filter);
    if (to_render.empty())
        return;

    GLShaderProgram* facet_shader = needs_facet_shader ?
        GUI::wxGetApp().get_shader("surface_color_preview") : nullptr;
    GLShaderProgram* texture_shader = needs_texture_shader ?
        GUI::wxGetApp().get_shader("surface_texture_preview") : nullptr;
    if (facet_shader == nullptr && texture_shader == nullptr)
        return;

    const SurfaceColorPreviewRenderState preview_state =
        begin_surface_color_preview_render();
    GLShaderProgram* active_shader = nullptr;
    for (GLVolumeWithIdAndZ& volume : to_render) {
        const bool uses_texture =
            texture_candidates.find(volume.first) != texture_candidates.end();
        GLShaderProgram* shader = uses_texture ? texture_shader : facet_shader;
        if (shader == nullptr)
            continue;
        if (shader != active_shader) {
            if (active_shader != nullptr)
                active_shader->stop_using();
            shader->start_using();
            active_shader = shader;
        }

        const int print_volume_type =
            volume.first->partly_inside ? static_cast<int>(m_print_volume.type) : -1;
        volume.first->render_surface_color_preview(
            shader, view_matrix, projection_matrix, m_z_range, m_clipping_plane,
            print_volume_type, m_print_volume.data, m_print_volume.zs);
    }
    if (active_shader != nullptr)
        active_shader->stop_using();
    end_surface_color_preview_render(preview_state);
}

void GLVolumeCollection::render(GUI::ERenderPipelineStage            render_pipeline_stage,
                                GLVolumeCollection::ERenderType      type,
                                bool                                 disable_cullface,
                                const Transform3d&                   view_matrix,
                                const Transform3d&                   projection_matrix,
                                std::function<bool(const GLVolume&)> filter_func,
                                bool                                 with_outline,
                                bool                                 with_surface_color_previews) const
{
    LodRenderPassScope lod_render_pass_scope(GUI::ERenderPipelineStage::Silhouette != render_pipeline_stage);

    GLVolumeWithIdAndZList to_render = volumes_to_render(volumes, type, view_matrix, filter_func);
    if (to_render.empty())
        return;

    GLShaderProgram* shader = GUI::wxGetApp().get_current_shader();
    if (shader == nullptr)
        return;

    GLShaderProgram* sink_shader = GUI::wxGetApp().get_shader("flat");
    GLShaderProgram* edges_shader = GUI::wxGetApp().get_shader("flat");

    if (type == ERenderType::Transparent) {
        glsafe(::glEnable(GL_BLEND));
        glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
    }

    glsafe(::glCullFace(GL_BACK));
    if (disable_cullface)
        glsafe(::glDisable(GL_CULL_FACE));

    for (GLVolumeWithIdAndZ& volume : to_render) {
#if ENABLE_MODIFIERS_ALWAYS_TRANSPARENT
        if (type == ERenderType::Transparent) {
            volume.first->force_transparent = true;
            //BOOST_LOG_TRIVIAL(info) << boost::format("transparent rendering...");
        }
        //else
        //    BOOST_LOG_TRIVIAL(info) << boost::format("opaque rendering...");
#endif // ENABLE_MODIFIERS_ALWAYS_TRANSPARENT
        volume.first->set_render_color();
#if ENABLE_MODIFIERS_ALWAYS_TRANSPARENT
        if (type == ERenderType::Transparent)
            volume.first->force_transparent = false;
#endif // ENABLE_MODIFIERS_ALWAYS_TRANSPARENT

        // render sinking contours of non-hovered volumes
        if (GUI::ERenderPipelineStage::Silhouette != render_pipeline_stage) {
            shader->stop_using();
            if (sink_shader != nullptr)
            {
                sink_shader->start_using();
                if (m_show_sinking_contours)
                {
                    if (volume.first->is_sinking() && !volume.first->is_below_printbed() &&
                        volume.first->hover == GLVolume::HS_None && !volume.first->force_sinking_contours)
                    {
                        volume.first->render_sinking_contours();
                    }
                }
                sink_shader->stop_using();
            }
            shader->start_using();
        }

        if (GUI::ERenderPipelineStage::Silhouette != render_pipeline_stage) {
            if (!volume.first->model.is_initialized())
                shader->set_uniform("uniform_color", volume.first->render_color);
            if (volume.first->is_wipe_tower) {
                // disable cliping effect for wipe tower
                std::array<float, 2> max_range = { -FLT_MAX, FLT_MAX };
                shader->set_uniform("z_range", max_range);
            }
            else {
                shader->set_uniform("z_range", m_z_range);
            }
            shader->set_uniform("clipping_plane", m_clipping_plane);
            shader->set_uniform("use_color_clip_plane", m_use_color_clip_plane);
            shader->set_uniform("color_clip_plane", m_color_clip_plane);
            shader->set_uniform("uniform_color_clip_plane_1", m_color_clip_plane_colors[0]);
            shader->set_uniform("uniform_color_clip_plane_2", m_color_clip_plane_colors[1]);

            if (volume.first->partly_inside) {
                //only partly inside volume need to be painted with boundary check
                shader->set_uniform("print_volume.type", static_cast<int>(m_print_volume.type));
                shader->set_uniform("print_volume.xy_data", m_print_volume.data);
                shader->set_uniform("print_volume.z_data", m_print_volume.zs);
            }
            else {
                //shader->set_uniform("color_bed_exclude_area.enable", 0);
                //use -1 ad a invalid type
                shader->set_uniform("print_volume.type", -1);
            }

            GUI::PartPlate*      curr_plate = GUI::wxGetApp().plater()->get_partplate_list().get_selected_plate();
            bool                 is_multi_color;
            const BoundingBoxf3& exclude_area = curr_plate->get_color_bed_exclude_area_cache(&is_multi_color);
            shader->set_uniform("color_bed_exclude_area.enable", static_cast<int>(is_multi_color));
            if (is_multi_color) {
                std::array<float, 4> xy_data{(float)exclude_area.min.x(), (float)exclude_area.min.y(), (float)exclude_area.max.x(), (float)exclude_area.max.y()};
                shader->set_uniform("color_bed_exclude_area.xy_data", xy_data);
                std::array<float, 2> zs{(float)exclude_area.min.z(), (float)exclude_area.max.z()};
                shader->set_uniform("color_bed_exclude_area.z_data", zs);
            }

            bool  enable_support;
            int   support_threshold_angle = get_selection_support_threshold_angle(enable_support);
    
            float normal_z  = -::cos(Geometry::deg2rad((float) support_threshold_angle));
  
            shader->set_uniform("volume_world_matrix", volume.first->world_matrix());
            shader->set_uniform("slope.actived", m_slope.isGlobalActive && !volume.first->is_modifier && !volume.first->is_wipe_tower);
            shader->set_uniform("slope.volume_world_normal_matrix", static_cast<Matrix3f>(volume.first->world_matrix().matrix().block(0, 0, 3, 3).inverse().transpose().cast<float>()));
            shader->set_uniform("slope.normal_z", normal_z);

    #if ENABLE_ENVIRONMENT_MAP
            unsigned int environment_texture_id = GUI::wxGetApp().plater()->get_environment_texture_id();
            bool use_environment_texture = environment_texture_id > 0 && GUI::wxGetApp().app_config->get("use_environment_map") == "1";
            shader->set_uniform("use_environment_tex", use_environment_texture);
            if (use_environment_texture)
                glsafe(::glBindTexture(GL_TEXTURE_2D, environment_texture_id));
    #endif // ENABLE_ENVIRONMENT_MAP
            glcheck();

            volume.first->model.set_color(volume.first->render_color);
            const Transform3d model_matrix = volume.first->world_matrix();
            shader->set_uniform("view_model_matrix", view_matrix * model_matrix);
            shader->set_uniform("projection_matrix", projection_matrix);
            const Matrix3d view_normal_matrix = view_matrix.matrix().block(0, 0, 3, 3) * model_matrix.matrix().block(0, 0, 3, 3).inverse().transpose();
            shader->set_uniform("view_normal_matrix", view_normal_matrix);
		    //BBS: add outline related logic
            //if (with_outline && volume.first->selected)
            //    volume.first->render_with_outline(view_matrix * model_matrix);
            //else
            // A complete, verified GPU Store draws the source surface directly.
            // Try it BEFORE legacy rendering: get_facets() expands millions of
            // compatibility triangles, which would then be drawn every frame.
            auto* test_canvas = GUI::wxGetApp().plater()->get_current_canvas3D();
            const bool test_observing = type == ERenderType::Opaque && test_canvas &&
                test_canvas->gpu_paint_test_body_capture_armed();
            std::optional<GpuPaintTestBodyRender> test_body_storage;
            if (test_observing) test_body_storage.emplace();
            auto* test_body = test_observing ? &*test_body_storage : nullptr;
            struct TestBodyScope {
                GpuPaintTestBodyRender* previous; bool active;
                ~TestBodyScope() { if (active) test_body_render_output = previous; }
            } test_body_scope {test_body_render_output, test_observing || test_body_render_output != nullptr};
            if (test_body_scope.active) test_body_render_output = test_body;
            bool gpu_complete_pending = false;
            bool retain_current_legacy_cache = false;
            const bool gpu_complete = type == ERenderType::Opaque &&
                GUI::gpu_paint_render_committed_scene_overlay(
                    *volume.first, view_matrix, projection_matrix,
                    m_z_range, m_clipping_plane, true,
                    &gpu_complete_pending, &retain_current_legacy_cache, nullptr,
                    test_body);
            if (gpu_complete_pending) {
                // All visible volumes contribute to one frame-level receipt.
                // A complete volume must not hide another volume's cold body.
                if (auto* canvas = GUI::wxGetApp().plater()->get_current_canvas3D())
                    canvas->gpu_paint_scene_display_pending(!gpu_complete && !retain_current_legacy_cache);
            }
            if ((gpu_complete || gpu_complete_pending) &&
                !volume.first->mmuseg_models.empty() &&
                (gpu_complete || !retain_current_legacy_cache)) {
                // Ordinary Page staging retires the expanded legacy image.
                // Annotation verification may instead retain a cache proved
                // current for both the Model annotation and source mesh owner.
                log_scene_legacy_memory(*volume.first, "native_cache_retire_before", nullptr, volume.first->mmuseg_ts, volume.first->mmuseg_models);
                volume.first->mmuseg_models.clear();
                volume.first->mmuseg_ts = 0;
                volume.first->mmuseg_geometry.reset();
                log_scene_legacy_memory(*volume.first, "native_cache_retire_after", nullptr, volume.first->mmuseg_ts, volume.first->mmuseg_models);
            }
            if (!gpu_complete) {
                // A complete Store image may take several frames to stage.
                // During that time, draw the source surface without expanding
                // tens of millions of duplicate legacy paint triangles.
                if (gpu_complete_pending && !retain_current_legacy_cache) {
                    if (volume.first->is_left_handed())
                        glsafe(::glFrontFace(GL_CW));
                    glsafe(::glCullFace(GL_BACK));
                    if (volume.first->tverts_range ==
                            std::make_pair<size_t, size_t>(0, -1))
                        volume.first->model.render();
                    else
                        volume.first->model.render(volume.first->tverts_range);
                    if (volume.first->is_left_handed())
                        glsafe(::glFrontFace(GL_CCW));
                } else {
                    volume.first->render();
                }
                // Inherited values still need the exact legacy baseline.
                if (type == ERenderType::Opaque && !gpu_complete_pending)
                    GUI::gpu_paint_render_committed_scene_overlay(
                        *volume.first, view_matrix, projection_matrix,
                        m_z_range, m_clipping_plane, false, nullptr, nullptr, nullptr,
                        test_body);
            }
            if (test_observing) {
                test_body->pending = gpu_complete_pending;
                if (gpu_complete_pending) test_body->complete = false;
                test_body->sinking_before = m_show_sinking_contours && volume.first->is_sinking() &&
                    !volume.first->is_below_printbed() && volume.first->hover == GLVolume::HS_None &&
                    !volume.first->force_sinking_contours;
                test_body->sinking_after = m_show_sinking_contours && volume.first->is_sinking() &&
                    !volume.first->is_below_printbed() && (volume.first->hover != GLVolume::HS_None ||
                    volume.first->force_sinking_contours);
                test_canvas->gpu_paint_test_observe_body(*volume.first, *test_body, view_matrix,
                    projection_matrix, m_z_range, m_clipping_plane);
            }
        }
        else if(volume.first->selected) {
            shader->set_uniform("u_model_matrix", volume.first->world_matrix());
            // A silhouette depends only on the source surface, never on paint
            // subdivisions. Calling render() here expanded/drew the full legacy
            // color mesh even when the visible pass already used the GPU Store.
            if (volume.first->is_active) {
                if (volume.first->is_left_handed())
                    glsafe(::glFrontFace(GL_CW));
                glsafe(::glCullFace(GL_BACK));
                if (volume.first->tverts_range == std::make_pair<size_t, size_t>(0, -1))
                    volume.first->model.render();
                else
                    volume.first->model.render(volume.first->tverts_range);
                if (volume.first->is_left_handed())
                    glsafe(::glFrontFace(GL_CCW));
            }
        }

#if ENABLE_ENVIRONMENT_MAP
        if (use_environment_texture)
            glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
#endif // ENABLE_ENVIRONMENT_MAP

        glsafe(::glBindBuffer(GL_ARRAY_BUFFER, 0));
        glsafe(::glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0));
    }

    // Surface-color overlays belong to the Prepare canvas only. Callers from
    // G-code Preview and Assemble keep the legacy shell/toolpath rendering.
    if (with_surface_color_previews &&
        GUI::ERenderPipelineStage::Silhouette != render_pipeline_stage) {
        shader->stop_using();
        render_surface_color_previews(type, view_matrix, projection_matrix, filter_func);
        shader->start_using();
    }

    if (m_show_sinking_contours) {
        shader->stop_using();
        if (sink_shader != nullptr) {
            sink_shader->start_using();
            for (GLVolumeWithIdAndZ& volume : to_render) {
                // render sinking contours of hovered/displaced volumes
                if (volume.first->is_sinking() && !volume.first->is_below_printbed() &&
                    (volume.first->hover != GLVolume::HS_None || volume.first->force_sinking_contours)) {
                    glsafe(::glDepthFunc(GL_ALWAYS));
                    volume.first->render_sinking_contours();
                    glsafe(::glDepthFunc(GL_LESS));
                }
            }
            sink_shader->start_using();
        }
        shader->start_using();
    }

    if (disable_cullface)
        glsafe(::glEnable(GL_CULL_FACE));

    if (type == ERenderType::Transparent)
        glsafe(::glDisable(GL_BLEND));
}

bool GLVolumeCollection::check_outside_state(const BuildVolume &build_volume, ModelInstanceEPrintVolumeState *out_state) const
{
    if (GUI::wxGetApp().plater() == NULL)
    {
        if (out_state != nullptr)
            *out_state = ModelInstancePVS_Inside;
        return false;
    }

    const Model&        model              = GUI::wxGetApp().plater()->model();
    auto                volume_below       = [](GLVolume& volume) -> bool
        { return volume.object_idx() != -1 && volume.volume_idx() != -1 && volume.is_below_printbed(); };
    // Volume is partially below the print bed, thus a pre-calculated convex hull cannot be used.
    auto                volume_sinking     = [](GLVolume& volume) -> bool
        { return volume.object_idx() != -1 && volume.volume_idx() != -1 && volume.is_sinking(); };
    const bool belt_machine = GUI::wxGetApp().preset_bundle->machine_is_belt();
    // Cached bounding box of a volume above the print bed.
    auto volume_bbox = [volume_sinking, &model, belt_machine](GLVolume& volume) -> BoundingBoxf3 {
        if (belt_machine &&
            volume.object_idx() >= 0 && volume.volume_idx() >= 0 && volume.instance_idx() >= 0 &&
            volume.object_idx() < int(model.objects.size()) &&
            volume.instance_idx() < int(model.objects[volume.object_idx()]->instances.size())) {
            const ModelInstance* instance = model.objects[volume.object_idx()]->instances[volume.instance_idx()];
            if (instance != nullptr && instance->has_old_transformation()) {
                Transform3d m = instance->get_old_transformation().get_matrix() * volume.get_volume_transformation().get_matrix();
                Vec3d ofs2ass = volume.get_offset_to_assembly() * (GLVolume::explosion_ratio - 1.0);
                Vec3d volofs2obj = volume.get_volume_transformation().get_offset() * (GLVolume::explosion_ratio - 1.0);
                m.translation()(2) += volume.get_sla_shift_z();
                m.translate(ofs2ass + volofs2obj);
                return volume_sinking(volume) ?
                    volume.transformed_non_sinking_bounding_box(m) :
                    volume.transformed_convex_hull_bounding_box(m);
            }
        }
        if (volume_sinking(volume))
            return volume.transformed_non_sinking_bounding_box();
        return volume.transformed_convex_hull_bounding_box();
    };

// Cached 3D convex hull of a volume above the print bed.
    auto                volume_convex_mesh = [volume_sinking, &model](GLVolume& volume) -> const TriangleMesh&
        { return volume_sinking(volume) ? model.objects[volume.object_idx()]->volumes[volume.volume_idx()]->mesh() : *volume.convex_hull(); };

    ModelInstanceEPrintVolumeState overall_state = ModelInstancePVS_Inside;
    //Creality: check by object basis
    std::map<int, std::vector<BuildVolume::ObjectState>> obj_states; // object id - state
    bool contained_min_one = false;

    //BBS: add instance judge logic, besides to original volume judge logic
    std::map<int64_t, ModelInstanceEPrintVolumeState> model_state;

    GUI::PartPlate* curr_plate = GUI::wxGetApp().plater()->get_partplate_list().get_selected_plate();

    // check_outside_state() uses the selected plate's build volume, so only volumes
    // belonging to that plate may contribute to its outside state.
    auto belongs_to_current_plate = [curr_plate, &model](const GLVolume& volume) {
        if (volume.is_wipe_tower)
            return volume.object_idx() == 1000 + curr_plate->get_index();

        const int object_idx   = volume.object_idx();
        const int instance_idx = volume.instance_idx();
        if (object_idx < 0 || instance_idx < 0 || object_idx >= static_cast<int>(model.objects.size()) ||
            model.objects[object_idx] == nullptr ||
            instance_idx >= static_cast<int>(model.objects[object_idx]->instances.size()))
            return true;

        return curr_plate->contain_instance(object_idx, instance_idx);
    };

    const Pointfs& pp_bed_shape = curr_plate->get_shape();    
    double printable_height = build_volume.printable_height();
    BuildVolume plate_build_volume = BuildVolume(pp_bed_shape, printable_height);
    std::vector<BoundingBoxf3> exclude_areas = curr_plate->get_exclude_areas();
    
    //Creality
    bool is_multi_color;
    const BoundingBoxf3& exclude_area = curr_plate->get_color_bed_exclude_area_cache(&is_multi_color);
    
    for (GLVolume* volume : this->volumes) 
    {
        if (!belongs_to_current_plate(*volume)) {
            volume->is_outside    = false;
            volume->partly_inside = false;
            continue;
        }

        if (! volume->is_modifier && (volume->shader_outside_printer_detection_enabled || (! volume->is_wipe_tower && volume->composite_id.volume_id >= 0))) {
            BuildVolume::ObjectState state;
            const BoundingBoxf3& bb = volume_bbox(*volume);
            if (volume_below(*volume))
                state = BuildVolume::ObjectState::Below;
            else {
                switch (plate_build_volume.type()) {
                case BuildVolume_Type::Belt:
                case BuildVolume_Type::Rectangle:
                //FIXME this test does not evaluate collision of a build volume bounding box with non-convex objects.
                    if (!is_multi_color) state = plate_build_volume.volume_state_bbox(bb);
                    else state = plate_build_volume.volume_state_bbox(bb, exclude_area);
                    break;
                case BuildVolume_Type::Circle:
                case BuildVolume_Type::Convex:
                //FIXME doing test on convex hull until we learn to do test on non-convex polygons efficiently.
                case BuildVolume_Type::Custom:
                    state = plate_build_volume.object_state(volume_convex_mesh(*volume).its, volume->world_matrix().cast<float>(), volume_sinking(*volume));
                    break;
                default:
                    // Ignore, don't produce any collision.
                    state = BuildVolume::ObjectState::Inside;
                    break;
                }
                assert(state != BuildVolume::ObjectState::Below);
            }
            int object_ID = volume->model_object_ID;
            obj_states[object_ID].push_back(state);

            int64_t comp_id = ((int64_t)volume->composite_id.object_id << 32) | ((int64_t)volume->composite_id.instance_id);
            volume->is_outside = state != BuildVolume::ObjectState::Inside;
            //volume->partly_inside = (state == BuildVolume::ObjectState::Colliding);
            if (volume->printable) {
                if (overall_state == ModelInstancePVS_Inside && volume->is_outside) {
                    overall_state = ModelInstancePVS_Fully_Outside;
                }
                if (overall_state == ModelInstancePVS_Fully_Outside && volume->is_outside &&
                    (state == BuildVolume::ObjectState::Colliding)) {
                    overall_state = ModelInstancePVS_Partly_Outside;
                }
                contained_min_one |= !volume->is_outside;
            }

            ModelInstanceEPrintVolumeState volume_state;
            // if (volume->is_outside && (plate_build_volume.bounding_volume().intersects(volume->bounding_box())))
            if (volume->is_outside && (state == BuildVolume::ObjectState::Colliding))
                volume_state = ModelInstancePVS_Partly_Outside;
            else if (volume->is_outside)
                volume_state = ModelInstancePVS_Fully_Outside;
            else
                volume_state = ModelInstancePVS_Inside;

            if (model_state.find(comp_id) != model_state.end()) {
                if (model_state[comp_id] != ModelInstancePVS_Partly_Outside) {
                    if (volume_state == ModelInstancePVS_Partly_Outside)
                        model_state[comp_id] = ModelInstancePVS_Partly_Outside;
                    else if (model_state[comp_id] != volume_state) {
                        model_state[comp_id] = ModelInstancePVS_Partly_Outside;
                    }
                }
            } else {
                model_state[comp_id] = volume_state;
            }

            if (model_state[comp_id] == ModelInstancePVS_Partly_Outside) {
                overall_state = ModelInstancePVS_Partly_Outside;
                BOOST_LOG_TRIVIAL(debug) << "instance includes " << volume->name << " is partially outside of bed";
            }
        }
    }

    for (GLVolume* volume : this->volumes)
    {
        if (! volume->is_modifier && (volume->shader_outside_printer_detection_enabled || (! volume->is_wipe_tower && volume->composite_id.volume_id >= 0)))
        {
            int64_t comp_id = ((int64_t)volume->composite_id.object_id << 32) | ((int64_t)volume->composite_id.instance_id);
            if (model_state.find(comp_id) != model_state.end())
            {
                if (model_state[comp_id] == ModelInstancePVS_Partly_Outside) {
                    volume->partly_inside = true;
                }
                else
                    volume->partly_inside = false;
            }
        }
    }

    if (out_state != nullptr) 
    {
        *out_state = overall_state;
        // Creality: the part of object that belowed its plater is not considered out of bounds
        if (*out_state == ModelInstancePVS_Partly_Outside) {
            bool contained_outside = false;
            for (auto& pair : obj_states) {
                bool fully_outside = true;
                bool inside        = true;
                for (BuildVolume::ObjectState s : pair.second) {
                    if (s != BuildVolume::ObjectState::Below && s != BuildVolume::ObjectState::Inside) {
                        inside = false;
                    }
                    if (s == BuildVolume::ObjectState::Inside || s == BuildVolume::ObjectState::Colliding)
                        fully_outside = false;
                }
                // Creality: the fully outside object do not participate in statistics
                if (fully_outside)
                    continue;

                if (!inside)
                {
                    contained_outside = true;
                    break;
                }
            }
            if (!contained_outside)
                *out_state = ModelInstancePVS_Inside;
        }
    }
    return contained_min_one;
}

void GLVolumeCollection::reset_outside_state()
{
    for (GLVolume* volume : this->volumes)
    {
        if (volume != nullptr) {
            volume->is_outside = false;
            volume->partly_inside = false;
        }
    }
}

void GLVolumeCollection::update_colors_by_config(const DynamicPrintConfig *config)
{
    using ColorItem = std::pair<std::string, ColorRGBA>;
    std::vector<ColorItem> colors;

    std::vector<std::string> filament_colors;
    if (GUI::wxGetApp().plater() != nullptr)
        filament_colors = GUI::wxGetApp().plater()->get_extruder_colors_from_plater_config();
    else {
        const ConfigOptionStrings* filamemts_opt = dynamic_cast<const ConfigOptionStrings*>(config->option("filament_colour"));
        if (filamemts_opt == nullptr)
            return;
        filament_colors = filamemts_opt->values;
    }

    size_t colors_count = filament_colors.size();
    if (colors_count == 0)
        return;
    colors.resize(colors_count);

    for (unsigned int i = 0; i < colors_count; ++i) {
        ColorRGBA          rgba;
        const std::string& fil_color = filament_colors[i];
        if (decode_color(fil_color, rgba))
            colors[i] = {fil_color, rgba};
    }

    for (GLVolume* volume : volumes) {
        if (volume == nullptr || volume->is_modifier || volume->is_wipe_tower || volume->volume_idx() < 0)
            continue;

        int extruder_id = volume->extruder_id - 1;
        if (extruder_id < 0 || (int)colors.size() <= extruder_id)
            extruder_id = 0;

        const ColorItem& color = colors[extruder_id];
        if (!color.first.empty()) {
            float old_a   = volume->color.a();
            volume->color = color.second;
            volume->color.a(old_a);
        }
    }
}

void GLVolumeCollection::update_colors_by_extruder(const DynamicPrintConfig *config, bool is_update_alpha)
{
    
    using ColorItem = std::pair<std::string, ColorRGBA>;
    std::vector<ColorItem> colors;

    if (static_cast<PrinterTechnology>(config->opt_int("printer_technology")) == ptSLA) {
        const std::string& txt_color = config->opt_string("material_colour").empty() ?
                                       print_config_def.get("material_colour")->get_default_value<ConfigOptionString>()->value :
                                       config->opt_string("material_colour");
        ColorRGBA rgba;
        if (decode_color(txt_color, rgba))
            colors.push_back({ txt_color, rgba });
    }
    else {
        std::vector<std::string> filament_colors;
        if (GUI::wxGetApp().plater() != nullptr)
            filament_colors = GUI::wxGetApp().plater()->get_extruder_colors_from_plater_config();
        else {
            const ConfigOptionStrings* filamemts_opt = dynamic_cast<const ConfigOptionStrings*>(config->option("filament_colour"));
            if (filamemts_opt == nullptr)
                return;
            filament_colors = filamemts_opt->values;
        }

        size_t colors_count = filament_colors.size();
        if (colors_count == 0)
            return;
        colors.resize(colors_count);

        for (unsigned int i = 0; i < colors_count; ++i) {
            ColorRGBA rgba;
            const std::string& fil_color = filament_colors[i];
            if (decode_color(fil_color, rgba))
                colors[i] = { fil_color, rgba };
        }
    }

    for (size_t vol_idx = 0; vol_idx < volumes.size(); ++vol_idx) {
        GLVolume* volume = volumes[vol_idx];
        if (volume == nullptr || volume->is_modifier || volume->is_wipe_tower || volume->volume_idx() < 0)
            continue;

        int extruder_id = volume->extruder_id - 1;
        if (extruder_id < 0 || (int)colors.size() <= extruder_id)
            extruder_id = 0;

        const ColorItem& color = colors[extruder_id];
        if (!color.first.empty()) {
            if (!is_update_alpha) {
                float old_a   = volume->color.a();
                ColorRGBA new_color = color.second;
                new_color.a(old_a);

                if (m_use_volume_color_override) {
                    auto it = m_volume_color_overrides.find((unsigned int)vol_idx);
                    if (it != m_volume_color_overrides.end()) {
                        it->second.original_color = new_color;
                        continue;
                    }
                }

                volume->color = new_color;
            } else {
                if (m_use_volume_color_override) {
                    auto it = m_volume_color_overrides.find((unsigned int)vol_idx);
                    if (it != m_volume_color_overrides.end()) {
                        it->second.original_color = color.second;
                        continue;
                    }
                }

                volume->color = color.second;
            }
        }
    }
}

void GLVolumeCollection::set_transparency(float alpha)
{
    for (GLVolume *volume : volumes) {
        if (volume == nullptr || volume->is_modifier || volume->is_wipe_tower || (volume->volume_idx() < 0))
            continue;

        volume->color.a(alpha);
    }
}

std::vector<double> GLVolumeCollection::get_current_print_zs(bool active_only) const
{
    // Collect layer top positions of all volumes.
    std::vector<double> print_zs;
    for (GLVolume *vol : this->volumes)
    {
        if (!active_only || vol->is_active)
            append(print_zs, vol->print_zs);
    }
    std::sort(print_zs.begin(), print_zs.end());

    // Replace intervals of layers with similar top positions with their average value.
    int n = int(print_zs.size());
    int k = 0;
    for (int i = 0; i < n;) {
        int j = i + 1;
        coordf_t zmax = print_zs[i] + EPSILON;
        for (; j < n && print_zs[j] <= zmax; ++ j) ;
        print_zs[k ++] = (j > i + 1) ? (0.5 * (print_zs[i] + print_zs[j - 1])) : print_zs[i];
        i = j;
    }
    if (k < n)
        print_zs.erase(print_zs.begin() + k, print_zs.end());

    return print_zs;
}

void GLVolumeCollection::getVolumeZrange(double& minz, double& maxz)const {
    if (!volumes.empty())
    {
        BoundingBoxf3 ret;
        for (const GLVolume* volume : this->volumes) {
            ret.merge(volume->transformed_bounding_box());
        }
        minz = ret.min(2);
        maxz = ret.max(2);
    }
}

size_t GLVolumeCollection::cpu_memory_used() const
{
	size_t memsize = sizeof(*this) + this->volumes.capacity() * sizeof(GLVolume);
	for (const GLVolume *volume : this->volumes)
		memsize += volume->cpu_memory_used();
	return memsize;
}

size_t GLVolumeCollection::gpu_memory_used() const
{
	size_t memsize = 0;
	for (const GLVolume *volume : this->volumes)
		memsize += volume->gpu_memory_used();
	return memsize;
}

std::string GLVolumeCollection::log_memory_info() const
{
	return " (GLVolumeCollection RAM: " + format_memsize_MB(this->cpu_memory_used()) + " GPU: " + format_memsize_MB(this->gpu_memory_used()) + " Both: " + format_memsize_MB(this->gpu_memory_used()) + ")";
}

void GLVolumeCollection::set_color_clip_plane(const Vec3d& cp_normal, double offset)
{
    for (int i = 0; i < 3; ++i)
        m_color_clip_plane[i] = -cp_normal[i];
    m_color_clip_plane[3] = offset;
}

void GLVolumeCollection::set_range(double low, double high)
{
    for (GLVolume* vol : this->volumes) 
        vol->set_range(low, high);
}

void GLVolumeCollection::set_z_range(float min_z, float max_z)
{
    m_z_range[0] = min_z; m_z_range[1] = max_z;
}

void GLVolumeCollection::set_clipping_plane(const std::array<double, 4>& coeffs)
{
    m_clipping_plane = coeffs;
}

void GLVolumeCollection::set_print_volume(const PrintVolume& print_volume)
{
    m_print_volume = print_volume;
}

const std::array<float, 2>& GLVolumeCollection::get_z_range() const
{
    return m_z_range;
}

const std::array<double, 4>& GLVolumeCollection::get_clipping_plane() const
{
    return m_clipping_plane;
}

void GLVolumeCollection::clear()
{
    for (auto* v : volumes) {
        release_volume(v);
        delete v;
    }

    volumes.clear();
}

void GLVolumeCollection::release_volume(GLVolume* volume)
{
    if (volume->ori_mesh) {
        auto itr = g_mesh_volumes.find(volume->ori_mesh);
        if (itr != g_mesh_volumes.end()) {
            std::set<GLVolume*>& volume_arr = itr->second;

            volume_arr.erase(volume);
            if (volume_arr.empty())
                g_mesh_volumes.erase(itr);
        }
    }
}

static void thick_lines_to_geometry(
    const Lines&               lines,
    const std::vector<double>& widths,
    const std::vector<double>& heights,
    bool                       closed,
    double                     top_z,
    GUI::GLModel::Geometry&    geometry)
{
    assert(!lines.empty());
    if (lines.empty())
        return;

    enum Direction : unsigned char
    {
        Left,
        Right,
        Top,
        Bottom
    };

    // right, left, top, bottom
    std::array<int, 4> idx_prev    = { -1, -1, -1, -1 };
    std::array<int, 4> idx_initial = { -1, -1, -1, -1 };

    double bottom_z_prev = 0.0;
    Vec2d  b1_prev(Vec2d::Zero());
    Vec2d  v_prev(Vec2d::Zero());
    double len_prev = 0.0;
    double width_initial = 0.0;
    double bottom_z_initial = 0.0;

    // loop once more in case of closed loops
    const size_t lines_end = closed ? (lines.size() + 1) : lines.size();
    for (size_t ii = 0; ii < lines_end; ++ii) {
        const size_t i = (ii == lines.size()) ? 0 : ii;
        const Line& line = lines[i];
        const double bottom_z = top_z - heights[i];
        const double middle_z = 0.5 * (top_z + bottom_z);
        const double width = widths[i];

        const bool is_first = (ii == 0);
        const bool is_last = (ii == lines_end - 1);
        const bool is_closing = closed && is_last;

        const Vec2d v = unscale(line.vector()).normalized();
        const double len = unscale<double>(line.length());

        const Vec2d a = unscale(line.a);
        const Vec2d b = unscale(line.b);
        Vec2d a1 = a;
        Vec2d a2 = a;
        Vec2d b1 = b;
        Vec2d b2 = b;
        {
            const double dist = 0.5 * width;  // scaled
            const double dx = dist * v.x();
            const double dy = dist * v.y();
            a1 += Vec2d(+dy, -dx);
            a2 += Vec2d(-dy, +dx);
            b1 += Vec2d(+dy, -dx);
            b2 += Vec2d(-dy, +dx);
        }

        // calculate new XY normals
        const Vec2d xy_right_normal = unscale(line.normal()).normalized();

        std::array<int, 4> idx_a = { 0, 0, 0, 0 };
        std::array<int, 4> idx_b = { 0, 0, 0, 0 };
        int idx_last = int(geometry.vertices_count());

        const bool bottom_z_different = bottom_z_prev != bottom_z;
        bottom_z_prev = bottom_z;

        if (!is_first && bottom_z_different) {
            // Found a change of the layer thickness -> Add a cap at the end of the previous segment.
            geometry.add_triangle(idx_b[Bottom], idx_b[Left], idx_b[Top]);
            geometry.add_triangle(idx_b[Bottom], idx_b[Top], idx_b[Right]);
        }

        // Share top / bottom vertices if possible.
        if (is_first) {
            idx_a[Top] = idx_last++;
            geometry.add_vertex(Vec3f(a.x(), a.y(), top_z), Vec3f(0.0f, 0.0f, 1.0f));
        }
        else
            idx_a[Top] = idx_prev[Top];

        if (is_first || bottom_z_different) {
            // Start of the 1st line segment or a change of the layer thickness while maintaining the print_z.
            idx_a[Bottom] = idx_last++;
            geometry.add_vertex(Vec3f(a.x(), a.y(), bottom_z), Vec3f(0.0f, 0.0f, -1.0f));
            idx_a[Left] = idx_last++;
            geometry.add_vertex(Vec3f(a2.x(), a2.y(), middle_z), Vec3f(-xy_right_normal.x(), -xy_right_normal.y(), 0.0f));
            idx_a[Right] = idx_last++;
            geometry.add_vertex(Vec3f(a1.x(), a1.y(), middle_z), Vec3f(xy_right_normal.x(), xy_right_normal.y(), 0.0f));
        }
        else
            idx_a[Bottom] = idx_prev[Bottom];

        if (is_first) {
            // Start of the 1st line segment.
            width_initial = width;
            bottom_z_initial = bottom_z;
            idx_initial = idx_a;
        }
        else {
            // Continuing a previous segment.
            // Share left / right vertices if possible.
            const double v_dot = v_prev.dot(v);
            // To reduce gpu memory usage, we try to reuse vertices
            // To reduce the visual artifacts, due to averaged normals, we allow to reuse vertices only when any of two adjacent edges 
            // is longer than a fixed threshold.
            // The following value is arbitrary, it comes from tests made on a bunch of models showing the visual artifacts
            const double len_threshold = 2.5;

            // Generate new vertices if the angle between adjacent edges is greater than 45 degrees or thresholds conditions are met
            const bool sharp = (v_dot < 0.707) || (len_prev > len_threshold) || (len > len_threshold);
            if (sharp) {
                if (!bottom_z_different) {
                    // Allocate new left / right points for the start of this segment as these points will receive their own normals to indicate a sharp turn.
                    idx_a[Right] = idx_last++;
                    geometry.add_vertex(Vec3f(a1.x(), a1.y(), middle_z), Vec3f(xy_right_normal.x(), xy_right_normal.y(), 0.0f));
                    idx_a[Left] = idx_last++;
                    geometry.add_vertex(Vec3f(a2.x(), a2.y(), middle_z), Vec3f(-xy_right_normal.x(), -xy_right_normal.y(), 0.0f));
                    if (cross2(v_prev, v) > 0.0) {
                        // Right turn. Fill in the right turn wedge.
                        geometry.add_triangle(idx_prev[Right], idx_a[Right], idx_prev[Top]);
                        geometry.add_triangle(idx_prev[Right], idx_prev[Bottom], idx_a[Right]);
                    }
                    else {
                        // Left turn. Fill in the left turn wedge.
                        geometry.add_triangle(idx_prev[Left], idx_prev[Top], idx_a[Left]);
                        geometry.add_triangle(idx_prev[Left], idx_a[Left], idx_prev[Bottom]);
                    }
                }
            }
            else {
                if (!bottom_z_different) {
                    // The two successive segments are nearly collinear.
                    idx_a[Left]  = idx_prev[Left];
                    idx_a[Right] = idx_prev[Right];
                }
            }
            if (is_closing) {
                if (!sharp) {
                    if (!bottom_z_different) {
                        // Closing a loop with smooth transition. Unify the closing left / right vertices.
                        geometry.set_vertex(idx_initial[Left], geometry.extract_position_3(idx_prev[Left]), geometry.extract_normal_3(idx_prev[Left]));
                        geometry.set_vertex(idx_initial[Right], geometry.extract_position_3(idx_prev[Right]), geometry.extract_normal_3(idx_prev[Right]));
                        geometry.remove_vertex(geometry.vertices_count() - 1);
                        geometry.remove_vertex(geometry.vertices_count() - 1);
                        // Replace the left / right vertex indices to point to the start of the loop.
                        const size_t indices_count = geometry.indices_count();
                        for (size_t u = indices_count - 24; u < indices_count; ++u) {
                            const unsigned int id = geometry.extract_index(u);
                            if (id == (unsigned int)idx_prev[Left])
                                geometry.set_index(u, (unsigned int)idx_initial[Left]);
                            else if (id == (unsigned int)idx_prev[Right])
                                geometry.set_index(u, (unsigned int)idx_initial[Right]);
                        }
                    }
                }
                // This is the last iteration, only required to solve the transition.
                break;
            }
        }

        // Only new allocate top / bottom vertices, if not closing a loop.
        if (is_closing)
            idx_b[Top] = idx_initial[Top];
        else {
            idx_b[Top] = idx_last++;
            geometry.add_vertex(Vec3f(b.x(), b.y(), top_z), Vec3f(0.0f, 0.0f, 1.0f));
        }

        if (is_closing && width == width_initial && bottom_z == bottom_z_initial)
            idx_b[Bottom] = idx_initial[Bottom];
        else {
            idx_b[Bottom] = idx_last++;
            geometry.add_vertex(Vec3f(b.x(), b.y(), bottom_z), Vec3f(0.0f, 0.0f, -1.0f));
        }
        // Generate new vertices for the end of this line segment.
        idx_b[Left] = idx_last++;
        geometry.add_vertex(Vec3f(b2.x(), b2.y(), middle_z), Vec3f(-xy_right_normal.x(), -xy_right_normal.y(), 0.0f));
        idx_b[Right] = idx_last++;
        geometry.add_vertex(Vec3f(b1.x(), b1.y(), middle_z), Vec3f(xy_right_normal.x(), xy_right_normal.y(), 0.0f));

        idx_prev = idx_b;
        bottom_z_prev = bottom_z;
        b1_prev = b1;
        v_prev = v;
        len_prev = len;

        if (bottom_z_different && (closed || (!is_first && !is_last))) {
            // Found a change of the layer thickness -> Add a cap at the beginning of this segment.
            geometry.add_triangle(idx_a[Bottom], idx_a[Right], idx_a[Top]);
            geometry.add_triangle(idx_a[Bottom], idx_a[Top], idx_a[Left]);
        }

        if (!closed) {
            // Terminate open paths with caps.
            if (is_first) {
                geometry.add_triangle(idx_a[Bottom], idx_a[Right], idx_a[Top]);
                geometry.add_triangle(idx_a[Bottom], idx_a[Top], idx_a[Left]);
            }
            // We don't use 'else' because both cases are true if we have only one line.
            if (is_last) {
                geometry.add_triangle(idx_b[Bottom], idx_b[Left], idx_b[Top]);
                geometry.add_triangle(idx_b[Bottom], idx_b[Top], idx_b[Right]);
            }
        }

        // Add quads for a straight hollow tube-like segment.
        // bottom-right face
        geometry.add_triangle(idx_a[Bottom], idx_b[Bottom], idx_b[Right]);
        geometry.add_triangle(idx_a[Bottom], idx_b[Right], idx_a[Right]);
        // top-right face
        geometry.add_triangle(idx_a[Right], idx_b[Right], idx_b[Top]);
        geometry.add_triangle(idx_a[Right], idx_b[Top], idx_a[Top]);
        // top-left face
        geometry.add_triangle(idx_a[Top], idx_b[Top], idx_b[Left]);
        geometry.add_triangle(idx_a[Top], idx_b[Left], idx_a[Left]);
        // bottom-left face
        geometry.add_triangle(idx_a[Left], idx_b[Left], idx_b[Bottom]);
        geometry.add_triangle(idx_a[Left], idx_b[Bottom], idx_a[Bottom]);
    }
}

// caller is responsible for supplying NO lines with zero length
static void thick_lines_to_geometry(
    const Lines3&              lines,
    const std::vector<double>& widths,
    const std::vector<double>& heights,
    bool                       closed,
    GUI::GLModel::Geometry&    geometry)
{
    assert(!lines.empty());
    if (lines.empty())
        return;

    enum Direction : unsigned char
    {
        Left,
        Right,
        Top,
        Bottom
    };

    // left, right, top, bottom
    std::array<int, 4> idx_prev    = { -1, -1, -1, -1 };
    std::array<int, 4> idx_initial = { -1, -1, -1, -1 };

    double z_prev = 0.0;
    double len_prev = 0.0;
    Vec3d  n_right_prev = Vec3d::Zero();
    Vec3d  n_top_prev = Vec3d::Zero();
    Vec3d  unit_v_prev = Vec3d::Zero();
    double width_initial = 0.0;

    // new vertices around the line endpoints
    // left, right, top, bottom
    std::array<Vec3d, 4> a = { Vec3d::Zero(), Vec3d::Zero(), Vec3d::Zero(), Vec3d::Zero() };
    std::array<Vec3d, 4> b = { Vec3d::Zero(), Vec3d::Zero(), Vec3d::Zero(), Vec3d::Zero() };

    // loop once more in case of closed loops
    const size_t lines_end = closed ? (lines.size() + 1) : lines.size();
    for (size_t ii = 0; ii < lines_end; ++ii) {
        const size_t i = (ii == lines.size()) ? 0 : ii;

        const Line3& line = lines[i];
        const double height = heights[i];
        const double width = widths[i];

        const Vec3d unit_v = unscale(line.vector()).normalized();
        const double len = unscale<double>(line.length());

        Vec3d n_top = Vec3d::Zero();
        Vec3d n_right = Vec3d::Zero();

        if (line.a.x() == line.b.x() && line.a.y() == line.b.y()) {
            // vertical segment
            n_top = Vec3d::UnitY();
            n_right = Vec3d::UnitX();
            if (line.a.z() < line.b.z())
                n_right = -n_right;
        }
        else {
            // horizontal segment
            n_right = unit_v.cross(Vec3d::UnitZ()).normalized();
            n_top = n_right.cross(unit_v).normalized();
        }

        const Vec3d rl_displacement = 0.5 * width * n_right;
        const Vec3d tb_displacement = 0.5 * height * n_top;
        const Vec3d l_a = unscale(line.a);
        const Vec3d l_b = unscale(line.b);

        a[Right]  = l_a + rl_displacement;
        a[Left]   = l_a - rl_displacement;
        a[Top]    = l_a + tb_displacement;
        a[Bottom] = l_a - tb_displacement;
        b[Right]  = l_b + rl_displacement;
        b[Left]   = l_b - rl_displacement;
        b[Top]    = l_b + tb_displacement;
        b[Bottom] = l_b - tb_displacement;

        const Vec3d n_bottom = -n_top;
        const Vec3d n_left = -n_right;

        std::array<int, 4> idx_a = { 0, 0, 0, 0};
        std::array<int, 4> idx_b = { 0, 0, 0, 0 };
        int idx_last = int(geometry.vertices_count());

        const bool z_different = (z_prev != l_a.z());
        z_prev = l_b.z();

        // Share top / bottom vertices if possible.
        if (ii == 0) {
            idx_a[Top] = idx_last++;
            geometry.add_vertex((Vec3f)a[Top].cast<float>(), (Vec3f)n_top.cast<float>());
        }
        else
            idx_a[Top] = idx_prev[Top];

        if (ii == 0 || z_different) {
            // Start of the 1st line segment or a change of the layer thickness while maintaining the print_z.
            idx_a[Bottom] = idx_last++;
            geometry.add_vertex((Vec3f)a[Bottom].cast<float>(), (Vec3f)n_bottom.cast<float>());
            idx_a[Left] = idx_last++;
            geometry.add_vertex((Vec3f)a[Left].cast<float>(), (Vec3f)n_left.cast<float>());
            idx_a[Right] = idx_last++;
            geometry.add_vertex((Vec3f)a[Right].cast<float>(), (Vec3f)n_right.cast<float>());
        }
        else
            idx_a[Bottom] = idx_prev[Bottom];

        if (ii == 0) {
            // Start of the 1st line segment.
            width_initial = width;
            idx_initial =  idx_a;
        }
        else {
            // Continuing a previous segment.
            // Share left / right vertices if possible.
            const double v_dot = unit_v_prev.dot(unit_v);
            const bool is_right_turn = n_top_prev.dot(unit_v_prev.cross(unit_v)) > 0.0;

            // To reduce gpu memory usage, we try to reuse vertices
            // To reduce the visual artifacts, due to averaged normals, we allow to reuse vertices only when any of two adjacent edges 
            // is longer than a fixed threshold.
            // The following value is arbitrary, it comes from tests made on a bunch of models showing the visual artifacts
            const double len_threshold = 2.5;

            // Generate new vertices if the angle between adjacent edges is greater than 45 degrees or thresholds conditions are met
            const bool is_sharp = v_dot < 0.707 || len_prev > len_threshold || len > len_threshold;
            if (is_sharp) {
                // Allocate new left / right points for the start of this segment as these points will receive their own normals to indicate a sharp turn.
                idx_a[Right] = idx_last++;
                geometry.add_vertex((Vec3f)a[Right].cast<float>(), (Vec3f)n_right.cast<float>());
                idx_a[Left] = idx_last++;
                geometry.add_vertex((Vec3f)a[Left].cast<float>(), (Vec3f)n_left.cast<float>());

                if (is_right_turn) {
                    // Right turn. Fill in the right turn wedge.
                    geometry.add_triangle(idx_prev[Right], idx_a[Right], idx_prev[Top]);
                    geometry.add_triangle(idx_prev[Right], idx_prev[Bottom], idx_a[Right]);
                }
                else {
                    // Left turn. Fill in the left turn wedge.
                    geometry.add_triangle(idx_prev[Left], idx_prev[Top], idx_a[Left]);
                    geometry.add_triangle(idx_prev[Left], idx_a[Left], idx_prev[Bottom]);
                }
            }
            else {
                // The two successive segments are nearly collinear.
                idx_a[Left] = idx_prev[Left];
                idx_a[Right] = idx_prev[Right];
            }

            if (ii == lines.size()) {
                if (!is_sharp) {
                    // Closing a loop with smooth transition. Unify the closing left / right vertices.
                    geometry.set_vertex(idx_initial[Left], geometry.extract_position_3(idx_prev[Left]), geometry.extract_normal_3(idx_prev[Left]));
                    geometry.set_vertex(idx_initial[Right], geometry.extract_position_3(idx_prev[Right]), geometry.extract_normal_3(idx_prev[Right]));
                    geometry.remove_vertex(geometry.vertices_count() - 1);
                    geometry.remove_vertex(geometry.vertices_count() - 1);
                    // Replace the left / right vertex indices to point to the start of the loop.
                    const size_t indices_count = geometry.indices_count();
                    for (size_t u = indices_count - 24; u < indices_count; ++u) {
                        const unsigned int id = geometry.extract_index(u);
                        if (id == (unsigned int)idx_prev[Left])
                            geometry.set_index(u, (unsigned int)idx_initial[Left]);
                        else if (id == (unsigned int)idx_prev[Right])
                            geometry.set_index(u, (unsigned int)idx_initial[Right]);
                    }
                }

                // This is the last iteration, only required to solve the transition.
                break;
            }
        }

        // Only new allocate top / bottom vertices, if not closing a loop.
        if (closed && ii + 1 == lines.size())
            idx_b[Top] = idx_initial[Top];
        else {
            idx_b[Top] = idx_last++;
            geometry.add_vertex((Vec3f)b[Top].cast<float>(), (Vec3f)n_top.cast<float>());
        }

        if (closed && ii + 1 == lines.size() && width == width_initial)
            idx_b[Bottom] = idx_initial[Bottom];
        else {
            idx_b[Bottom] = idx_last++;
            geometry.add_vertex((Vec3f)b[Bottom].cast<float>(), (Vec3f)n_bottom.cast<float>());
        }

        // Generate new vertices for the end of this line segment.
        idx_b[Left] = idx_last++;
        geometry.add_vertex((Vec3f)b[Left].cast<float>(), (Vec3f)n_left.cast<float>());
        idx_b[Right] = idx_last++;
        geometry.add_vertex((Vec3f)b[Right].cast<float>(), (Vec3f)n_right.cast<float>());

        idx_prev = idx_b;
        n_right_prev = n_right;
        n_top_prev = n_top;
        unit_v_prev = unit_v;
        len_prev = len;

        if (!closed) {
            // Terminate open paths with caps.
            if (i == 0) {
                geometry.add_triangle(idx_a[Bottom], idx_a[Right], idx_a[Top]);
                geometry.add_triangle(idx_a[Bottom], idx_a[Top], idx_a[Left]);
            }

            // We don't use 'else' because both cases are true if we have only one line.
            if (i + 1 == lines.size()) {
                geometry.add_triangle(idx_b[Bottom], idx_b[Left], idx_b[Top]);
                geometry.add_triangle(idx_b[Bottom], idx_b[Top], idx_b[Right]);
            }
        }

        // Add quads for a straight hollow tube-like segment.
        // bottom-right face
        geometry.add_triangle(idx_a[Bottom], idx_b[Bottom], idx_b[Right]);
        geometry.add_triangle(idx_a[Bottom], idx_b[Right], idx_a[Right]);
        // top-right face
        geometry.add_triangle(idx_a[Right], idx_b[Right], idx_b[Top]);
        geometry.add_triangle(idx_a[Right], idx_b[Top], idx_a[Top]);
        // top-left face
        geometry.add_triangle(idx_a[Top], idx_b[Top], idx_b[Left]);
        geometry.add_triangle(idx_a[Top], idx_b[Left], idx_a[Left]);
        // bottom-left face
        geometry.add_triangle(idx_a[Left], idx_b[Left], idx_b[Bottom]);
        geometry.add_triangle(idx_a[Left], idx_b[Bottom], idx_a[Bottom]);
    }
}

void _3DScene::thick_lines_to_verts(
    const Lines&               lines,
    const std::vector<double>& widths,
    const std::vector<double>& heights,
    bool                       closed,
    double                     top_z,
    GUI::GLModel::Geometry&    geometry)
{
    thick_lines_to_geometry(lines, widths, heights, closed, top_z, geometry);
}

void _3DScene::thick_lines_to_verts(
    const Lines3&              lines,
    const std::vector<double>& widths,
    const std::vector<double>& heights,
    bool                       closed,
    GUI::GLModel::Geometry&    geometry)
{
    thick_lines_to_geometry(lines, widths, heights, closed, geometry);
}

// Fill in the qverts and tverts with quads and triangles for the extrusion_path.
void _3DScene::extrusionentity_to_verts(const ExtrusionPath& extrusion_path, float print_z, const Point& copy, GUI::GLModel::Geometry& geometry)
{
    Polyline            polyline = extrusion_path.polyline;
    polyline.remove_duplicate_points();
    polyline.translate(copy);
    const Lines               lines = polyline.lines();
    std::vector<double> widths(lines.size(), extrusion_path.width);
    std::vector<double> heights(lines.size(), extrusion_path.height);
    thick_lines_to_verts(lines, widths, heights, false, print_z, geometry);
}

// Fill in the qverts and tverts with quads and triangles for the extrusion_loop.
void _3DScene::extrusionentity_to_verts(const ExtrusionLoop& extrusion_loop, float print_z, const Point& copy, GUI::GLModel::Geometry& geometry)
{
    Lines               lines;
    std::vector<double> widths;
    std::vector<double> heights;
    for (const ExtrusionPath& extrusion_path : extrusion_loop.paths) {
        Polyline            polyline = extrusion_path.polyline;
        polyline.remove_duplicate_points();
        polyline.translate(copy);
        const Lines lines_this = polyline.lines();
        append(lines, lines_this);
        widths.insert(widths.end(), lines_this.size(), extrusion_path.width);
        heights.insert(heights.end(), lines_this.size(), extrusion_path.height);
    }
    thick_lines_to_verts(lines, widths, heights, true, print_z, geometry);
}

// Fill in the qverts and tverts with quads and triangles for the extrusion_multi_path.
void _3DScene::extrusionentity_to_verts(const ExtrusionMultiPath& extrusion_multi_path, float print_z, const Point& copy, GUI::GLModel::Geometry& geometry)
{
    Lines               lines;
    std::vector<double> widths;
    std::vector<double> heights;
    for (const ExtrusionPath& extrusion_path : extrusion_multi_path.paths) {
        Polyline            polyline = extrusion_path.polyline;
        polyline.remove_duplicate_points();
        polyline.translate(copy);
        const Lines lines_this = polyline.lines();
        append(lines, lines_this);
        widths.insert(widths.end(), lines_this.size(), extrusion_path.width);
        heights.insert(heights.end(), lines_this.size(), extrusion_path.height);
    }
    thick_lines_to_verts(lines, widths, heights, false, print_z, geometry);
}

void _3DScene::extrusionentity_to_verts(const ExtrusionEntityCollection& extrusion_entity_collection, float print_z, const Point& copy, GUI::GLModel::Geometry& geometry)
{
    for (const ExtrusionEntity* extrusion_entity : extrusion_entity_collection.entities)
        extrusionentity_to_verts(extrusion_entity, print_z, copy, geometry);
}

void _3DScene::extrusionentity_to_verts(const ExtrusionEntity* extrusion_entity, float print_z, const Point& copy, GUI::GLModel::Geometry& geometry)
{
    if (extrusion_entity != nullptr) {
        auto* extrusion_path = dynamic_cast<const ExtrusionPath*>(extrusion_entity);
        if (extrusion_path != nullptr)
            extrusionentity_to_verts(*extrusion_path, print_z, copy, geometry);
        else {
            auto* extrusion_loop = dynamic_cast<const ExtrusionLoop*>(extrusion_entity);
            if (extrusion_loop != nullptr)
                extrusionentity_to_verts(*extrusion_loop, print_z, copy, geometry);
            else {
                auto* extrusion_multi_path = dynamic_cast<const ExtrusionMultiPath*>(extrusion_entity);
                if (extrusion_multi_path != nullptr)
                    extrusionentity_to_verts(*extrusion_multi_path, print_z, copy, geometry);
                else {
                    auto* extrusion_entity_collection = dynamic_cast<const ExtrusionEntityCollection*>(extrusion_entity);
                    if (extrusion_entity_collection != nullptr)
                        extrusionentity_to_verts(*extrusion_entity_collection, print_z, copy, geometry);
                    else
                        throw Slic3r::RuntimeError("Unexpected extrusion_entity type in to_verts()");
                }
            }
        }
    }
}

} // namespace Slic3r
