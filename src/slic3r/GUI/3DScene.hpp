#ifndef slic3r_3DScene_hpp_
#define slic3r_3DScene_hpp_

#include "libslic3r/libslic3r.h"
#include "libslic3r/Point.hpp"
#include "libslic3r/Line.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Color.hpp"
// BBS
#include "libslic3r/ObjectID.hpp"
#include "libslic3r/CustomGCode.hpp"

#include "GLModel.hpp"
#include "GLShader.hpp"
#include "MeshUtils.hpp"
#include "GLEnums.hpp"
#include "GpuSurfacePaint/Rendering/RenderObservation.hpp"

#include <functional>
#include <limits>
#include <optional>

#ifndef NDEBUG
#define HAS_GLSAFE
#endif // NDEBUG

#ifdef HAS_GLSAFE
    extern void glAssertRecentCallImpl(const char *file_name, unsigned int line, const char *function_name);
    inline void glAssertRecentCall() { glAssertRecentCallImpl(__FILE__, __LINE__, __FUNCTION__); }
    #define glsafe(cmd) do { cmd; glAssertRecentCallImpl(__FILE__, __LINE__, __FUNCTION__); } while (false)
    #define glcheck() do { glAssertRecentCallImpl(__FILE__, __LINE__, __FUNCTION__); } while (false)
#else // HAS_GLSAFE
    inline void glAssertRecentCall() { }
    #define glsafe(cmd) cmd
    #define glcheck()
#endif // HAS_GLSAFE
extern std::vector<Slic3r::ColorRGBA> get_extruders_colors();
extern float                          FullyTransparentMaterialThreshold;
extern float                          FullTransparentModdifiedToFixAlpha;
extern Slic3r::ColorRGBA              adjust_color_for_rendering(const Slic3r::ColorRGBA &colors);


namespace Slic3r {
class SLAPrintObject;
struct WipeTowerPreview;
enum  SLAPrintObjectStep : unsigned int;
class BuildVolume;
class DynamicPrintConfig;
class ExtrusionPath;
class ExtrusionMultiPath;
class ExtrusionLoop;
class ExtrusionEntity;
class ExtrusionEntityCollection;
class ModelObject;
class ModelVolume;
class Model;
class GLShaderProgram;
struct ImageTextureData;
struct SurfaceColorPreviewBuildState;
struct SurfaceTexturePreviewColorState;
class TextureMappingTargetColorResolver;
class TextureMappingRegionBaseSnapshot;
struct SurfaceTexturePreviewLayoutState;
namespace GUI { class GLTexture; }
enum ModelInstanceEPrintVolumeState : unsigned char;

using ModelObjectPtrs = std::vector<ModelObject*>;

// Return appropriate color based on the ModelVolume.
extern ColorRGBA color_from_model_volume(const ModelVolume& model_volume);

enum LOD_LEVEL {
    HIGH, // Origin data
    MIDDLE,
    SMALL,
};

// GUI-thread-only diagnostics for scene LOD rendering.
void begin_lod_render_diagnostics(int canvas_type);
void report_lod_render_diagnostics(int canvas_type);

// Explicit synchronous test snapshot only; no geometry, Page or GL ownership.
struct GpuPaintTestBodyRender {
    const char* route = "unavailable";
    const char* page_route = "none";
    bool complete = false, full_range = false, initialized = false;
    bool source_full = false, wireframe = false, pending = false;
    bool compact_display = false, accepted_page = false;
    bool sinking_before = false, sinking_after = false;
    uint64_t model_identity = 0, submitted_indices = 0, draw_calls = 0;
    uint64_t legacy_cache_timestamp = 0;
    bool cold_legacy = false;
    std::array<uint64_t, 8> cold{};
    std::array<uint64_t, 16> page{};
    GUI::GpuPaintRenderConsumer consumer = GUI::GpuPaintRenderConsumer::Scene;
    GUI::GpuPaintRenderBinding n1_binding;
    GUI::GpuPaintRenderObservation n1_render;
};
static_assert(sizeof(GpuPaintTestBodyRender)<=1536u);

class GLVolume
{
    static float          LOD_HIGH_ZOOM;
    static float          LOD_MIDDLE_ZOOM;
    static float          LOD_SMALL_ZOOM;
    static float          LAST_CAMERA_ZOOM_VALUE;
    mutable LOD_LEVEL     m_cur_lod_level    = LOD_LEVEL::HIGH;
    mutable unsigned char m_lod_update_index = 0;
    const Model*          m_source_model      = nullptr;

public:
    std::string name;

    static ColorRGBA DISABLED_COLOR;
    static ColorRGBA SLA_SUPPORT_COLOR;
    static ColorRGBA SLA_PAD_COLOR;
    static ColorRGBA NEUTRAL_COLOR;
    static ColorRGBA UNPRINTABLE_COLOR;
    static std::array<ColorRGBA, 5> MODEL_COLOR;
    static ColorRGBA MODEL_MIDIFIER_COL;
    static ColorRGBA MODEL_NEGTIVE_COL;
    static ColorRGBA SUPPORT_ENFORCER_COL;
    static ColorRGBA SUPPORT_BLOCKER_COL;
    static ColorRGBA MODEL_HIDDEN_COL;

    static void update_render_colors();
    static void load_render_colors();

    static float explosion_ratio;
    static float last_explosion_ratio;

    enum EHoverState : unsigned char
    {
        HS_None,
        HS_Hover,
        HS_Select,
        HS_Deselect
    };

    GLVolume(float r = 1.f, float g = 1.f, float b = 1.f, float a = 1.f, bool create_index_data = true);
    GLVolume(const ColorRGBA& color) : GLVolume(color.r(), color.g(), color.b(), color.a()) {}
    virtual ~GLVolume() = default;

    // BBS
    static bool simplify_mesh(std::shared_ptr<const TriangleMesh> mesh, std::shared_ptr<GUI::GLModel> model, LOD_LEVEL lod);
    
protected:
    Geometry::Transformation m_instance_transformation;
    Geometry::Transformation m_volume_transformation;
    // BBS
    Vec3d m_offset_to_assembly{ 0.0, 0.0, 0.0 };

    // Shift in z required by sla supports+pad
    double        m_sla_shift_z;
    // Bounding box of this volume, in unscaled coordinates.
    std::optional<BoundingBoxf3> m_transformed_bounding_box;
    // Convex hull of the volume, if any.
    std::shared_ptr<const TriangleMesh> m_convex_hull;
    // Bounding box of this volume, in unscaled coordinates.
    std::optional<BoundingBoxf3> m_transformed_convex_hull_bounding_box;
    // Bounding box of the non sinking part of this volume, in unscaled coordinates.
    std::optional<BoundingBoxf3> m_transformed_non_sinking_bounding_box;

    class SinkingContours
    {
        static const float HalfWidth;
        GLVolume& m_parent;
        GUI::GLModel m_model;
        BoundingBoxf3 m_old_box;
        //m_old_box can capture the changes when the model been scaled and been rotated
        //but it can not capture the changes when the model been mirrored
        //and this matrix to store the transformation of the model
        //to resolve bug https://zentao.creality.com/zentao/bug-view-8179.html
        Geometry::Transformation m_old_matrix_no_offset;
        Vec3d m_shift{ Vec3d::Zero() };

    public:
        SinkingContours(GLVolume& volume) : m_parent(volume) {}
        void render();

    private:
        void update();
    };

    SinkingContours m_sinking_contours;

	// guards m_state
    struct Configuration
    {
        bool     use_count      = false; // diff with glgizmoSimplify
        float    decimate_ratio = 50.f;  // in percent
        uint32_t wanted_count   = 0;     // initialize by percents
        float    max_error      = 1.;    // maximal quadric error

        bool operator==(const Configuration& rhs)
        {
            return (use_count == rhs.use_count && decimate_ratio == rhs.decimate_ratio && wanted_count == rhs.wanted_count &&
                    max_error == rhs.max_error);
        }
        bool operator!=(const Configuration& rhs) { return !(*this == rhs); }
    };
    struct State
    {
        enum Status { idle, running, cancelling };

        Status                                status   = idle;
        int                                   progress = 0; // percent of done work
        Configuration                         config;       // Configuration we started with.
        const ModelVolume*                    mv = nullptr;
        std::unique_ptr<indexed_triangle_set> result;
    };

public:
    // Color of the triangles / quads held by this volume.
    ColorRGBA color;
    // Color used to render this volume.
    ColorRGBA render_color;

    struct CompositeID {
        CompositeID(int object_id, int volume_id, int instance_id) : object_id(object_id), volume_id(volume_id), instance_id(instance_id) {}
        CompositeID() : object_id(-1), volume_id(-1), instance_id(-1) {}
        // Object ID, which is equal to the index of the respective ModelObject in Model.objects array.
        int             object_id;
        // Volume ID, which is equal to the index of the respective ModelVolume in ModelObject.volumes array.
        // If negative, it is an index of a geometry produced by the PrintObject for the respective ModelObject,
        // and which has no associated ModelVolume in ModelObject.volumes. For example, SLA supports.
        // Volume with a negative volume_id cannot be picked independently, it will pick the associated instance.
        int             volume_id;
        // Instance ID, which is equal to the index of the respective ModelInstance in ModelObject.instances array.
        int             instance_id;
		bool operator==(const CompositeID &rhs) const { return object_id == rhs.object_id && volume_id == rhs.volume_id && instance_id == rhs.instance_id; }
		bool operator!=(const CompositeID &rhs) const { return ! (*this == rhs); }
		bool operator< (const CompositeID &rhs) const
			{ return object_id < rhs.object_id || (object_id == rhs.object_id && (volume_id < rhs.volume_id || (volume_id == rhs.volume_id && instance_id < rhs.instance_id))); }
    };
    CompositeID         composite_id;
    // Fingerprint of the source geometry. For ModelVolumes, it is the ModelVolume::ID and ModelInstanceID,
    // for generated volumes it is the timestamp generated by PrintState::invalidate() or PrintState::set_done(),
    // and the associated ModelInstanceID.
    // Valid geometry_id should always be positive.
    std::pair<size_t, size_t> geometry_id;
    // An ID containing the extruder ID (used to select color).
    int                 	extruder_id;

    size_t                  model_object_ID{0};

    // Various boolean flags.
    struct {
	    // Is this object selected?
	    bool                selected : 1;
	    // Is this object disabled from selection?
	    bool                disabled : 1;
	    // Is this object printable?
	    bool                printable : 1;
        // Is this object visible(in assemble view)?
	    bool                visible : 1;
	    // Whether or not this volume is active for rendering
	    bool                is_active : 1;
	    // Whether or not to use this volume when applying zoom_to_volumes()
	    bool                zoom_to_volumes : 1;
	    // Wheter or not this volume is enabled for outside print volume detection in shader.
	    bool                shader_outside_printer_detection_enabled : 1;
	    // Wheter or not this volume is outside print volume.
	    bool                is_outside : 1;
        bool                partly_inside : 1;
	    // Wheter or not this volume has been generated from a modifier
	    bool                is_modifier : 1;
	    // Wheter or not this volume has been generated from the wipe tower
        bool                is_wipe_tower : 1;
	    // Wheter or not this volume has been generated from an extrusion path
	    bool                is_extrusion_path : 1;
	    // Wheter or not to always render this volume using its own alpha
	    bool                force_transparent : 1;
	    // Whether or not always use the volume's own color (not using SELECTED/HOVER/DISABLED/OUTSIDE)
	    bool                force_native_color : 1;
        // Whether or not to keep MMU-painted RGB colors while applying the volume's render alpha
        bool                preserve_mmuseg_colors : 1;
        // Whether or not render this volume in neutral
        bool                force_neutral_color : 1;
        // Whether or not to force rendering of sinking contours
        bool                force_sinking_contours : 1;
        // Is render for picking
        bool                picking : 1;
    };

    // Is mouse or rectangle selection over this object to select/deselect it ?
    EHoverState         	hover;

    GUI::GLModel            model;

	std::shared_ptr<GUI::GLModel> model_small;
    std::shared_ptr<GUI::GLModel> model_middle;

    const TriangleMesh*     ori_mesh{nullptr};
    // raycaster used for picking
    std::shared_ptr<GUI::MeshRaycaster> mesh_raycaster;
    // BBS
    mutable std::vector<GUI::GLModel> mmuseg_models;
    mutable ObjectBase::Timestamp       mmuseg_ts;
    // Exact source mesh owner of the expanded annotation cache.
    mutable std::weak_ptr<const TriangleMesh> mmuseg_geometry;

    // Lazily built ImageMap overlay. Legacy RGBA-facet CPU geometry keeps its
    // shared background job. ImageTexture uses independent P3N3T2/texture weak
    // caches, and only the render thread creates or releases OpenGL resources.
    // The immutable payload snapshot avoids copying a potentially large atlas.
    mutable GUI::GLModel                                  surface_color_preview_model;
    mutable std::shared_ptr<SurfaceColorPreviewBuildState> surface_color_preview_build;
    mutable std::shared_ptr<const ImageTextureData>       surface_texture_preview_data;
    mutable std::shared_ptr<GUI::GLTexture>               surface_texture_preview_texture;
    // Retain one completed prediction across Preview off/on toggles.
    mutable std::shared_ptr<GUI::GLTexture>               surface_texture_preview_last_result;
    mutable uint64_t                                     surface_texture_preview_last_result_signature { 0 };
    mutable std::shared_ptr<SurfaceTexturePreviewColorState> surface_texture_preview_color_build;
    mutable std::shared_ptr<const TextureMappingTargetColorResolver> surface_color_preview_target_colors;
    mutable ObjectBase::Timestamp                         surface_color_preview_ts{0};
    mutable const TriangleMesh*                           surface_color_preview_mesh{nullptr};
    mutable uint64_t                                      surface_color_preview_signature{0};
    mutable bool                                          surface_color_preview_is_texture{false};
    mutable bool                                          surface_texture_preview_failed{false};

    // Ranges of triangle and quad indices to be rendered.
    std::pair<size_t, size_t>   tverts_range;

    // If the qverts or tverts contain thick extrusions, then offsets keeps pointers of the starts
    // of the extrusions per layer.
    std::vector<coordf_t>       print_zs;
    // Offset into qverts & tverts, or offsets into indices stored into an OpenGL name_index_buffer.
    std::vector<size_t>         offsets;

    // used in clone operation preview
    std::vector<Vec3f> m_volume_preview_offsets;

    // Bounding box of this volume, in unscaled coordinates.
    BoundingBoxf3 bounding_box() const {
        return this->model.get_bounding_box();
    }

    void set_color(const ColorRGBA& rgba)        { color = rgba; }
    void set_render_color(const ColorRGBA& rgba) { render_color = rgba; }
    // Sets render color in dependence of current state
    void set_render_color();
    // set color according to model volume
    void set_color_from_model_volume(const ModelVolume& model_volume);

    const Geometry::Transformation& get_instance_transformation() const { return m_instance_transformation; }
    void set_instance_transformation(const Geometry::Transformation& transformation) { m_instance_transformation = transformation; set_bounding_boxes_as_dirty(); }
    void set_instance_transformation(const Transform3d& transform) { m_instance_transformation.set_matrix(transform); set_bounding_boxes_as_dirty(); }

    Vec3d get_instance_offset() const { return m_instance_transformation.get_offset(); }
    double get_instance_offset(Axis axis) const { return m_instance_transformation.get_offset(axis); }

    void set_instance_offset(const Vec3d& offset) { m_instance_transformation.set_offset(offset); set_bounding_boxes_as_dirty(); }
    void set_instance_offset(Axis axis, double offset) { m_instance_transformation.set_offset(axis, offset); set_bounding_boxes_as_dirty(); }

    Vec3d get_instance_rotation() const { return m_instance_transformation.get_rotation(); }
    double get_instance_rotation(Axis axis) const { return m_instance_transformation.get_rotation(axis); }

    void set_instance_rotation(const Vec3d& rotation) { m_instance_transformation.set_rotation(rotation); set_bounding_boxes_as_dirty(); }
    void set_instance_rotation(Axis axis, double rotation) { m_instance_transformation.set_rotation(axis, rotation); set_bounding_boxes_as_dirty(); }

    Vec3d get_instance_scaling_factor() const { return m_instance_transformation.get_scaling_factor(); }
    double get_instance_scaling_factor(Axis axis) const { return m_instance_transformation.get_scaling_factor(axis); }

    void set_instance_scaling_factor(const Vec3d& scaling_factor) { m_instance_transformation.set_scaling_factor(scaling_factor); set_bounding_boxes_as_dirty(); }
    void set_instance_scaling_factor(Axis axis, double scaling_factor) { m_instance_transformation.set_scaling_factor(axis, scaling_factor); set_bounding_boxes_as_dirty(); }

    Vec3d get_instance_mirror() const { return m_instance_transformation.get_mirror(); }
    double get_instance_mirror(Axis axis) const { return m_instance_transformation.get_mirror(axis); }

    void set_instance_mirror(const Vec3d& mirror) { m_instance_transformation.set_mirror(mirror); set_bounding_boxes_as_dirty(); }
    void set_instance_mirror(Axis axis, double mirror) { m_instance_transformation.set_mirror(axis, mirror); set_bounding_boxes_as_dirty(); }

    const Geometry::Transformation& get_volume_transformation() const { return m_volume_transformation; }
    void set_volume_transformation(const Geometry::Transformation& transformation) { m_volume_transformation = transformation; set_bounding_boxes_as_dirty(); }
    void set_volume_transformation(const Transform3d& transform) { m_volume_transformation.set_matrix(transform); set_bounding_boxes_as_dirty(); }

    Vec3d get_volume_offset() const { return m_volume_transformation.get_offset(); }
    double get_volume_offset(Axis axis) const { return m_volume_transformation.get_offset(axis); }

    void set_volume_offset(const Vec3d& offset) { m_volume_transformation.set_offset(offset); set_bounding_boxes_as_dirty(); }
    void set_volume_offset(Axis axis, double offset) { m_volume_transformation.set_offset(axis, offset); set_bounding_boxes_as_dirty(); }

    Vec3d get_volume_rotation() const { return m_volume_transformation.get_rotation(); }
    double get_volume_rotation(Axis axis) const { return m_volume_transformation.get_rotation(axis); }

    void set_volume_rotation(const Vec3d& rotation) { m_volume_transformation.set_rotation(rotation); set_bounding_boxes_as_dirty(); }
    void set_volume_rotation(Axis axis, double rotation) { m_volume_transformation.set_rotation(axis, rotation); set_bounding_boxes_as_dirty(); }

    Vec3d get_volume_scaling_factor() const { return m_volume_transformation.get_scaling_factor(); }
    double get_volume_scaling_factor(Axis axis) const { return m_volume_transformation.get_scaling_factor(axis); }

    void set_volume_scaling_factor(const Vec3d& scaling_factor) { m_volume_transformation.set_scaling_factor(scaling_factor); set_bounding_boxes_as_dirty(); }
    void set_volume_scaling_factor(Axis axis, double scaling_factor) { m_volume_transformation.set_scaling_factor(axis, scaling_factor); set_bounding_boxes_as_dirty(); }

    Vec3d get_volume_mirror() const { return m_volume_transformation.get_mirror(); }
    double get_volume_mirror(Axis axis) const { return m_volume_transformation.get_mirror(axis); }

    void set_volume_mirror(const Vec3d& mirror) { m_volume_transformation.set_mirror(mirror); set_bounding_boxes_as_dirty(); }
    void set_volume_mirror(Axis axis, double mirror) { m_volume_transformation.set_mirror(axis, mirror); set_bounding_boxes_as_dirty(); }

    double get_sla_shift_z() const { return m_sla_shift_z; }
    void set_sla_shift_z(double z) { m_sla_shift_z = z; }

    void set_convex_hull(std::shared_ptr<const TriangleMesh> convex_hull) { m_convex_hull = std::move(convex_hull); }
    void set_convex_hull(const TriangleMesh &convex_hull) { m_convex_hull = std::make_shared<const TriangleMesh>(convex_hull); }
    void set_convex_hull(TriangleMesh &&convex_hull) { m_convex_hull = std::make_shared<const TriangleMesh>(std::move(convex_hull)); }

    void set_offset_to_assembly(const Vec3d& offset) { m_offset_to_assembly = offset; set_bounding_boxes_as_dirty(); }
    Vec3d get_offset_to_assembly() { return m_offset_to_assembly; }

    int                 object_idx() const { return this->composite_id.object_id; }
    int                 volume_idx() const { return this->composite_id.volume_id; }
    int                 instance_idx() const { return this->composite_id.instance_id; }

    Transform3d         world_matrix() const;
    bool                is_left_handed() const;

    const BoundingBoxf3& transformed_bounding_box() const;
    // non-caching variant
    BoundingBoxf3        transformed_convex_hull_bounding_box(const Transform3d &trafo) const;
    // caching variant
    const BoundingBoxf3& transformed_convex_hull_bounding_box() const;
    // non-caching variant
    BoundingBoxf3        transformed_non_sinking_bounding_box(const Transform3d& trafo) const;
    // caching variant
    const BoundingBoxf3& transformed_non_sinking_bounding_box() const;
    // convex hull
    const TriangleMesh*  convex_hull() const { return m_convex_hull.get(); }

    bool                empty() const { return this->model.is_empty(); }

    void                set_range(double low, double high);

    virtual void        render();
    bool                has_surface_color_preview() const;
    bool                has_surface_texture_preview() const;

    // Draws the active RGBA-facet or ImageTexture ImageMap as a second pass.
    // The caller owns shader lifetime so the collection can batch switches.
    void                render_surface_color_preview(
                            GLShaderProgram* shader,
                            const Transform3d& view_matrix,
                            const Transform3d& projection_matrix,
                            const std::array<float, 2>& z_range,
                            const std::array<double, 4>& clipping_plane,
                            int print_volume_type,
                            const std::array<float, 4>& print_volume_xy,
                            const std::array<float, 2>& print_volume_z);

    //BBS: add outline related logic and add virtual specifier
    virtual void        render_with_outline(const Transform3d &view_model_matrix);

    // for GLVolume instance rendering, used in object clone preview
    void setup_instance_offsets(const std::vector<Vec3f>& instances_offsets);
    BoundingBoxf3 clone_preview_bounding_box() const;
    void render_instanced(int type);
    void render_clone_single(int type);
    void release_instance_data();

    //BBS: add simple render function for thumbnail
    void set_source_model(const Model* model) { m_source_model = model; }
    void simple_render(GLShaderProgram* shader, const ModelObjectPtrs& model_objects, std::vector<ColorRGBA>& extruder_colors, bool ban_light =false);

    void                set_bounding_boxes_as_dirty() {
        m_transformed_bounding_box.reset();
        m_transformed_convex_hull_bounding_box.reset();
        m_transformed_non_sinking_bounding_box.reset();
    }

    bool                is_sla_support() const;
    bool                is_sla_pad() const;

    bool                is_sinking() const;
    bool                is_below_printbed() const;
    void                render_sinking_contours();

    // Return an estimate of the memory consumed by this class.
    size_t 				cpu_memory_used() const {
        return sizeof(*this) + this->model.cpu_memory_used() + this->print_zs.capacity() * sizeof(coordf_t) +
               this->offsets.capacity() * sizeof(size_t);
    }
    // Return an estimate of the memory held by GPU vertex buffers.
    size_t 				gpu_memory_used() const { return this->model.gpu_memory_used(); }
    size_t 				total_memory_used() const { return this->cpu_memory_used() + this->gpu_memory_used(); }

    // Disposable prepare-page appearance snapshots; appended to preserve prior offsets.
    mutable std::shared_ptr<const TextureMappingRegionBaseSnapshot> surface_color_preview_region_base;
    mutable std::string surface_color_preview_region_key;
    mutable std::shared_ptr<SurfaceTexturePreviewLayoutState> surface_texture_preview_region_layout;
};

// BBS
class GLWipeTowerVolume : public GLVolume {
public:
    GLWipeTowerVolume(const std::vector<ColorRGBA>& colors);
    void render() override;
    void render_with_outline(const Transform3d &view_model_matrix) override { render(); }

    std::vector<GUI::GLModel> model_per_colors;
    bool is_sliced = false;
    bool                              IsTransparent();

private:
    std::vector<ColorRGBA> m_colors;
};

typedef std::vector<GLVolume*> GLVolumePtrs;
typedef std::pair<GLVolume*, std::pair<unsigned int, double>> GLVolumeWithIdAndZ;
typedef std::vector<GLVolumeWithIdAndZ> GLVolumeWithIdAndZList;

class GLVolumeCollection
{
public:
    enum class ERenderType : unsigned char
    {
        Opaque,
        Transparent,
        All
    };

    struct PrintVolume
    {
        // see: Bed3D::EShapeType
        int type{ -1 };
        // data contains:
        // Rectangle:
        //   [0] = min.x, [1] = min.y, [2] = max.x, [3] = max.y
        // Circle:
        //   [0] = center.x, [1] = center.y, [3] = radius
        std::array<float, 4> data{};
        //   [0] = min z, [1] = max z
        std::array<float, 2> zs{};
    };

private:
    PrintVolume m_print_volume;
    PrintVolume m_render_volume;

    // z range for clipping in shaders. Preview-only renderers do not always
    // configure these fields, so the safe default must mean "no clipping".
    std::array<float, 2> m_z_range{
        -std::numeric_limits<float>::max(), std::numeric_limits<float>::max()
    };

    // plane coeffs for clipping in shaders
    std::array<double, 4> m_clipping_plane = GUI::ClippingPlane::ClipsNothing().get_data();

    // plane coeffs for render volumes with different colors in shaders
    // used by cut gizmo
    std::array<double, 4> m_color_clip_plane;
    bool m_use_color_clip_plane{ false };
    std::array<ColorRGBA, 2> m_color_clip_plane_colors{ ColorRGBA::RED(), ColorRGBA::BLUE() };

    // Per-volume color overrides (used by MeshBoolean gizmo to color A/B lists).
    struct VolumeColorOverrideState
    {
        ColorRGBA original_color;
        bool      original_force_native_color{false};
        bool      original_force_neutral_color{false};
        ColorRGBA override_color;
    };
    bool m_use_volume_color_override{false};
    std::unordered_map<unsigned int, VolumeColorOverrideState> m_volume_color_overrides;

    // Prepare-only Image Projection hides the target's previously committed
    // color overlay without touching live SurfaceColorData.
    std::set<std::pair<size_t, size_t>> m_suppressed_surface_color_previews;

    struct Slope
    {
        // toggle for slope rendering
        bool active{ false };//local active
        bool isGlobalActive{false};
        float normal_z;
    };

    Slope m_slope;
    bool m_show_sinking_contours = false;

public:
    GLVolumePtrs volumes;
    static std::map<const TriangleMesh*, std::set<GLVolume*>> g_mesh_volumes;//Shared between Preview and View3D page, to reuse vertex data objects in GLModel

    GLVolumeCollection() {
        set_default_slope_normal_z();

        //BBS init render volume
        m_render_volume.type = -1;
    }
    ~GLVolumeCollection() { clear(); }

    static void apply_custom_gcode(GLShaderProgram* shader, const CustomGCode::Info& gcode_info, const std::vector<std::string>& filament_std_colors);
    static void apply_custom_gcode(GLShaderProgram* shader, const CustomGCode::Info& gcode_info, const std::vector<ColorRGBA>& filament_colors);

    std::vector<int> load_object(
        const ModelObject 		*model_object,
        int                      obj_idx,
        const std::vector<int>	&instance_idxs,
        const std::string 		&color_by,
        bool 					 opengl_initialized,
        bool                    lod_enabled);

    int load_object_volume(
        const ModelObject *model_object,
        int                obj_idx,
        int                volume_idx,
        int                instance_idx,
        const std::string &color_by,
        bool 			   opengl_initialized,
        bool               in_assemble_view = false,
        bool               use_loaded_id = false,
        bool               lod_enabled = true);

    // Volume color override methods (for mesh boolean gizmo A/B lists).
    // Implemented by temporarily forcing GLVolume native colors. No redraw is scheduled here.
    void set_use_volume_color_override(bool use);
    void set_volume_color_override(unsigned int volume_idx, const std::array<float, 4>& color);
    void set_volumes_color_override(const std::vector<unsigned int>& volume_indices, const std::array<float, 4>& color);
    void clear_volume_color_override(unsigned int volume_idx);
    void clear_all_volume_color_overrides();
    void remap_volume_color_overrides(const std::vector<size_t>& old_to_new);
    void set_suppressed_surface_color_previews(
        std::set<std::pair<size_t, size_t>> identities);
    void clear_suppressed_surface_color_previews();

    // Load SLA auxiliary GLVolumes (for support trees or pad).
    void load_object_auxiliary(
        const SLAPrintObject           *print_object,
        int                             obj_idx,
        // pairs of <instance_idx, print_instance_idx>
        const std::vector<std::pair<size_t, size_t>>& instances,
        SLAPrintObjectStep              milestone,
        // Timestamp of the last change of the milestone
        size_t                          timestamp);

    int load_wipe_tower_preview(
        int obj_idx, float pos_x, float pos_y, const WipeTowerPreview& preview, float rotation_angle);

    int load_real_wipe_tower_preview(int obj_idx,float pos_x,float pos_y,const TriangleMesh& wt_mesh, const TriangleMesh& brim_mesh,bool render_brim,
        float rotation_angle,bool size_unknown, bool opengl_initialized);

    GLVolume* new_toolpath_volume(const ColorRGBA& rgba);
    GLVolume* new_nontoolpath_volume(const ColorRGBA& rgba);

    int get_selection_support_threshold_angle(bool&) const;
    // Render the volumes by OpenGL.
    //BBS: add outline drawing logic
    void render(GUI::ERenderPipelineStage render_pipeline_stage, ERenderType type, bool disable_cullface, const Transform3d& view_matrix, const Transform3d& projection_matrix,
                std::function<bool(const GLVolume &)> filter_func  = std::function<bool(const GLVolume &)>(), bool with_outline = true,
                bool with_surface_color_previews = false) const;

private:
    void render_surface_color_previews(ERenderType type, const Transform3d& view_matrix, const Transform3d& projection_matrix,
                                       std::function<bool(const GLVolume &)> filter_func = std::function<bool(const GLVolume &)>()) const;

public:
    // Clear the geometry
    void clear();

    void release_volume(GLVolume* volume);
    bool empty() const { return volumes.empty(); }
    void set_range(double low, double high);

    void set_print_volume(const PrintVolume& print_volume);

    void set_z_range(float min_z, float max_z);
    void set_clipping_plane(const std::array<double, 4>& coeffs);

    const std::array<float, 2>& get_z_range() const;
    const std::array<double, 4>& get_clipping_plane() const;

    void set_use_color_clip_plane(bool use) { m_use_color_clip_plane = use; }
    void set_color_clip_plane(const Vec3d& cp_normal, double offset);
    void set_color_clip_plane_colors(const std::array<ColorRGBA, 2>& colors) { m_color_clip_plane_colors = colors; }

    bool is_slope_GlobalActive() const { return m_slope.isGlobalActive; }
    bool is_slope_active() const { return m_slope.active; }
    void set_slope_active(bool active) { m_slope.active = active; }
    void set_slope_GlobalActive(bool active) { m_slope.isGlobalActive = active; }

    float get_slope_normal_z() const { return m_slope.normal_z; }
    void set_slope_normal_z(float normal_z) { m_slope.normal_z = normal_z; }
    void set_default_slope_normal_z() { m_slope.normal_z = -::cos(Geometry::deg2rad(90.0f - 45.0f)); }
    void set_show_sinking_contours(bool show) { m_show_sinking_contours = show; }

    // returns true if all the volumes are completely contained in the print volume
    // returns the containment state in the given out_state, if non-null
    bool check_outside_state(const Slic3r::BuildVolume& build_volume, ModelInstanceEPrintVolumeState* out_state) const;
    void reset_outside_state();

    void update_colors_by_extruder(const DynamicPrintConfig *config, bool is_update_alpha = true);
    void update_colors_by_config(const DynamicPrintConfig *config);

    // Returns a vector containing the sorted list of all the print_zs of the volumes contained in this collection
    std::vector<double> get_current_print_zs(bool active_only) const;
    void getVolumeZrange(double&minz,double&maxz)const;

    // Return an estimate of the memory consumed by this class.
    size_t 				cpu_memory_used() const;
    // Return an estimate of the memory held by GPU vertex buffers.
    size_t 				gpu_memory_used() const;
    size_t 				total_memory_used() const { return this->cpu_memory_used() + this->gpu_memory_used(); }
    // Return CPU, GPU and total memory log line.
    std::string         log_memory_info() const;
    
    void set_transparency(float alpha);

private:
    GLVolumeCollection(const GLVolumeCollection &other);
    GLVolumeCollection& operator=(const GLVolumeCollection &);
};

GLVolumeWithIdAndZList volumes_to_render(const GLVolumePtrs& volumes, GLVolumeCollection::ERenderType type, const Transform3d& view_matrix, std::function<bool(const GLVolume&)> filter_func = nullptr);

struct _3DScene
{
    static void thick_lines_to_verts(const Lines& lines, const std::vector<double>& widths, const std::vector<double>& heights, bool closed, double top_z, GUI::GLModel::Geometry& geometry);
    static void thick_lines_to_verts(const Lines3& lines, const std::vector<double>& widths, const std::vector<double>& heights, bool closed, GUI::GLModel::Geometry& geometry);
    static void extrusionentity_to_verts(const ExtrusionPath& extrusion_path, float print_z, const Point& copy, GUI::GLModel::Geometry& geometry);
    static void extrusionentity_to_verts(const ExtrusionLoop& extrusion_loop, float print_z, const Point& copy, GUI::GLModel::Geometry& geometry);
    static void extrusionentity_to_verts(const ExtrusionMultiPath& extrusion_multi_path, float print_z, const Point& copy, GUI::GLModel::Geometry& geometry);
    static void extrusionentity_to_verts(const ExtrusionEntityCollection& extrusion_entity_collection, float print_z, const Point& copy, GUI::GLModel::Geometry& geometry);
    static void extrusionentity_to_verts(const ExtrusionEntity* extrusion_entity, float print_z, const Point& copy, GUI::GLModel::Geometry& geometry);
};

}

#endif
