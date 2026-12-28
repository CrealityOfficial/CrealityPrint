#ifndef slic3r_Print_hpp_
#define slic3r_Print_hpp_

#include "Fill/FillAdaptive.hpp"
#include "Fill/FillLightning.hpp"
#include "Fill/Tower/FillLayerFilamentWipePacking.hpp"
#include "PrintBase.hpp"
#include "Exception.hpp"
#include "FDM/FlushReceiver/Plan.hpp"
#include "FilamentCompatibility.hpp"
#include "ZAA.hpp"
#include "IndependentIslandAnalysis.hpp"
#include "SupportRiskAnalysis.hpp"

#include "Geometry.hpp"
#include "BoundingBox.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "Flow.hpp"
#include "Point.hpp"
#include "Slicing.hpp"
#include "TriangleMeshSlicer.hpp"
#include "GCode/ToolOrdering.hpp"
#include "GCode/WipeTower.hpp"
#include "GCode/WipeTower2.hpp"
#include "FDM/WipeTowerPolicy.hpp"
#include "GCode/ThumbnailData.hpp"
#include "GCode/GCodeProcessor.hpp"
#include "GCode/PrintExecutionConflict.hpp"
#include "MultiMaterialSegmentation.hpp"
#include "MixedFilament.hpp"
#include "TextureMapping.hpp"
#include "libslic3r.h"

#include <Eigen/Geometry>

#include <cstdint>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "calib.hpp"
#include "ModelObject.hpp"

namespace creality {
    class MachineVender;
}

struct TempParamater;
namespace Slic3r {

namespace MultiDiameter {
struct PreparedExecutionInput;
class ExecutionModelWorkspace;
struct ModelGeometryCache;
class SupportPlanningWorkspace;
namespace ModelPlanning { class SurfaceWorkspace; }
}
class GCode;
class GCodeExportWriteTask;
struct GCodeExportPieces;
class ScopeGuard;
class Layer;
class LayerRegion;
class Surface;
class ModelObject;
class Print;
class PrintObject;
class SupportLayer;
// BBS
class TreeSupportData;
class TreeSupport;

class Debugger;

#define MARGIN_HEIGHT   1.5
#define MAX_OUTER_NOZZLE_DIAMETER   4
// BBS: move from PrintObjectSlice.cpp

bool slice_bl_function(const Slic3r::Model& model, const Slic3r::DynamicPrintConfig& config, const Slic3r::Calib_Params& _calibParams,
    const Slic3r::ThumbnailsList& thumbnailDatas, const TempParamater& tp, const int blType, const std::string& blName, const std::string& blDir, const std::string& resultDir);
// A Print-owned ZAA planning session supplies this worker-safe callback to the
// per-object planner. It deliberately carries no GUI state or object identity.
struct ZaaPathPlanningProgress {
    std::function<void(size_t sample_count)> advance_samples;

    explicit operator bool() const noexcept { return bool(advance_samples); }
};

struct VolumeSlices
{
    ObjectID                volume_id;
    std::vector<ExPolygons> slices;
};

struct groupedVolumeSlices
{
    int                     groupId = -1;
    std::vector<ObjectID>   volume_ids;
    ExPolygons              slices;
};

// Phase A local-Z dithering planner cache.
struct LocalZInterval
{
    size_t layer_id { 0 };
    double z_lo { 0.0 };
    double z_hi { 0.0 };
    double base_height { 0.0 };
    double sublayer_height { 0.0 };
    bool   has_mixed_paint { false };
    size_t first_sublayer_idx { 0 };
    size_t sublayer_count { 0 };
};

struct SubLayerPlan
{
    size_t layer_id { 0 };
    size_t pass_index { 0 };
    bool   split_interval { false };
    double z_lo { 0.0 };
    double z_hi { 0.0 };
    double print_z { 0.0 };
    double flow_height { 0.0 };
    std::vector<ExPolygons> painted_masks_by_extruder;
    ExPolygons              base_masks;
};

enum SupportNecessaryType {
    NoNeedSupp=0,
    SharpTail,
    Cantilever,
    LargeOverhang,
    Bridge
};

namespace FillAdaptive {
    struct Octree;
    struct OctreeDeleter;
    using OctreePtr = std::unique_ptr<Octree, OctreeDeleter>;
};

namespace FillLightning {
    class Generator;
    struct GeneratorDeleter;
    using GeneratorPtr = std::unique_ptr<Generator, GeneratorDeleter>;
}; // namespace FillLightning

// Print step IDs for keeping track of the print state.
// The Print steps are applied in this order.
enum PrintStep {
    psWipeTower,
    // Ordering of the tools on PrintObjects for a multi-material print.
    // psToolOrdering is a synonym to psWipeTower, as the Wipe Tower calculates and modifies the ToolOrdering,
    // while if printing without the Wipe Tower, the ToolOrdering is calculated as well.
    psToolOrdering = psWipeTower,
    psSkirtBrim,
    // Last step before G-code export, after this step is finished, the initial extrusion path preview
    // should be refreshed.
    psSlicingFinished = psSkirtBrim,
    psGCodeExport,
    psConflictCheck,
    psCount
};

enum PrintObjectStep {
    posSlice, posPerimeters,posEstimateCurledExtrusions, posPrepareInfill,
    posInfill, posIroning, posSupportMaterial, posSimplifyPath, posSimplifySupportPath, posZaaPathPlan,
    // BBS
    posDetectOverhangsForLift,
    posSimplifyWall, posSimplifyInfill,
    posCount,
};

// A PrintRegion object represents a group of volumes to print
// sharing the same config (including the same assigned extruder(s))
class PrintRegion
{
public:
    PrintRegion() = default;
    PrintRegion(const PrintRegionConfig &config);
    PrintRegion(const PrintRegionConfig &config, const size_t config_hash, int print_object_region_id = -1) : m_config(config), m_config_hash(config_hash), m_print_object_region_id(print_object_region_id) {}
    PrintRegion(PrintRegionConfig &&config);
    PrintRegion(PrintRegionConfig &&config, const size_t config_hash, int print_object_region_id = -1) : m_config(std::move(config)), m_config_hash(config_hash), m_print_object_region_id(print_object_region_id) {}
    PrintRegion(const PrintRegionConfig &config, const size_t config_hash, int print_object_region_id,
                unsigned int texture_mapping_base_override)
        : m_config(config), m_config_hash(config_hash), m_print_object_region_id(print_object_region_id),
          m_texture_mapping_base_override(texture_mapping_base_override) {}
    PrintRegion(PrintRegionConfig &&config, const size_t config_hash, int print_object_region_id,
                unsigned int texture_mapping_base_override)
        : m_config(std::move(config)), m_config_hash(config_hash), m_print_object_region_id(print_object_region_id),
          m_texture_mapping_base_override(texture_mapping_base_override) {}
    ~PrintRegion() = default;

// Methods NOT modifying the PrintRegion's state:
public:
    const PrintRegionConfig&    config() const throw() { return m_config; }
    size_t                      config_hash() const throw() { return m_config_hash; }
    // A color input for object-bound Texture Mapping, never an executable tool.
    // Zero retains the source model-part's base color.
    unsigned int                texture_mapping_base_override() const noexcept { return m_texture_mapping_base_override; }
    static size_t               identity_hash(size_t config_hash, unsigned int base_override) noexcept {
        return base_override == 0 ? config_hash : config_hash ^
            (size_t(base_override) + size_t(0x9e3779b9u) + (config_hash << 6) + (config_hash >> 2));
    }
    size_t                      identity_hash() const noexcept { return identity_hash(m_config_hash, m_texture_mapping_base_override); }
    // Identifier of this PrintRegion in the list of Print::m_print_regions.
    int                         print_region_id() const throw() { return m_print_region_id; }
    int                         print_object_region_id() const throw() { return m_print_object_region_id; }
	// 1-based extruder identifier for this region and role.
	unsigned int 				extruder(FlowRole role) const;
    Flow         flow(const PrintObject& object, FlowRole role, double layer_height, bool first_layer = false, float width = 0.0f) const;
    // Average diameter of nozzles participating on extruding this region.
    coordf_t                    nozzle_dmr_avg(const PrintConfig &print_config) const;
    // Average diameter of nozzles participating on extruding this region.
    coordf_t                    bridging_height_avg(const PrintConfig &print_config) const;

    // Collect 0-based extruder indices used to print this region's object.
	void                        collect_object_printing_extruders(const Print &print, std::vector<unsigned int> &object_extruders) const;
	static void                 collect_object_printing_extruders(const PrintConfig &print_config, const PrintRegionConfig &region_config, const bool has_brim, std::vector<unsigned int> &object_extruders);

// Methods modifying the PrintRegion's state:
public:
    void                        set_config(const PrintRegionConfig &config) { m_config = config; m_config_hash = m_config.hash(); }
    void                        set_config(PrintRegionConfig &&config) { m_config = std::move(config); m_config_hash = m_config.hash(); }
    void                        config_apply_only(const ConfigBase &other, const t_config_option_keys &keys, bool ignore_nonexistent = false)
                                        { m_config.apply_only(other, keys, ignore_nonexistent); m_config_hash = m_config.hash(); }
private:
    friend Print;
    friend void print_region_ref_inc(PrintRegion&);
    friend void print_region_ref_reset(PrintRegion&);
    friend int  print_region_ref_cnt(const PrintRegion&);

    PrintRegionConfig  m_config;
    size_t             m_config_hash;
    int                m_print_region_id { -1 };
    int                m_print_object_region_id { -1 };
    int                m_ref_cnt { 0 };
    unsigned int       m_texture_mapping_base_override { 0 };
};

inline bool operator==(const PrintRegion &lhs, const PrintRegion &rhs) {
    return lhs.config_hash() == rhs.config_hash() &&
        lhs.texture_mapping_base_override() == rhs.texture_mapping_base_override() && lhs.config() == rhs.config();
}
inline bool operator!=(const PrintRegion &lhs, const PrintRegion &rhs) { return ! (lhs == rhs); }

template<typename T>
class ConstVectorOfPtrsAdaptor {
public:
    // Returning a non-const pointer to const pointers to T.
    T * const *             begin() const { return m_data->data(); }
    T * const *             end()   const { return m_data->data() + m_data->size(); }
    const T*                front() const { return m_data->front(); }
    // BBS
    const T*                back()  const { return m_data->back(); }
    size_t                  size()  const { return m_data->size(); }
    bool                    empty() const { return m_data->empty(); }
    const T*                operator[](size_t i) const { return (*m_data)[i]; }
    const T*                at(size_t i) const { return m_data->at(i); }
    std::vector<const T*>   vector() const { return std::vector<const T*>(this->begin(), this->end()); }
protected:
    ConstVectorOfPtrsAdaptor(const std::vector<T*> *data) : m_data(data) {}
private:
    const std::vector<T*> *m_data;
};

typedef std::vector<Layer*>       LayerPtrs;
typedef std::vector<const Layer*> ConstLayerPtrs;
class ConstLayerPtrsAdaptor : public ConstVectorOfPtrsAdaptor<Layer> {
    friend PrintObject;
    ConstLayerPtrsAdaptor(const LayerPtrs *data) : ConstVectorOfPtrsAdaptor<Layer>(data) {}
};

typedef std::vector<SupportLayer*>        SupportLayerPtrs;
typedef std::vector<const SupportLayer*>  ConstSupportLayerPtrs;
class ConstSupportLayerPtrsAdaptor : public ConstVectorOfPtrsAdaptor<SupportLayer> {
    friend PrintObject;
    ConstSupportLayerPtrsAdaptor(const SupportLayerPtrs *data) : ConstVectorOfPtrsAdaptor<SupportLayer>(data) {}
};

class BoundingBoxf3;        // TODO: for temporary constructor parameter

// Single instance of a PrintObject.
// As multiple PrintObjects may be generated for a single ModelObject (their instances differ in rotation around Z),
// ModelObject's instancess will be distributed among these multiple PrintObjects.
struct PrintInstance
{
    // Parent PrintObject
    PrintObject 		*print_object;
    // Source ModelInstance of a ModelObject, for which this print_object was created.
	const ModelInstance *model_instance;
	// Shift of this instance's center into the world coordinates.
	Point 				 shift;
    
    BoundingBoxf3   get_bounding_box();
    Polygon get_convex_hull_2d();
    // SoftFever
    // 
    // instance id
    size_t               id;
    // Orca: unique id used by marlin/rrf cancel object feature
    size_t               unique_id;

    //BBS: instance_shift is too large because of multi-plate, apply without plate offset.
    Point shift_without_plate_offset() const;
};

typedef std::vector<PrintInstance> PrintInstances;

class PrintObjectRegions
{
public:
    // Bounding box of a ModelVolume transformed into the working space of a PrintObject, possibly
    // clipped by a layer range modifier.
    // Only Eigen types of Nx16 size are vectorized. This bounding box will not be vectorized.
    static_assert(sizeof(Eigen::AlignedBox<float, 3>) == 24, "Eigen::AlignedBox<float, 3> is not being vectorized, thus it does not need to be aligned");
    using BoundingBox = Eigen::AlignedBox<float, 3>;
    struct VolumeExtents {
        ObjectID             volume_id;
        BoundingBox          bbox;
    };

    struct VolumeRegion
    {
        // ID of the associated ModelVolume.
        const ModelVolume   *model_volume { nullptr };
        // Index of a parent VolumeRegion.
        int                  parent { -1 };
        // Pointer to PrintObjectRegions::all_regions, null for a negative volume.
        PrintRegion         *region { nullptr };
        // Pointer to VolumeExtents::bbox.
        const BoundingBox   *bbox { nullptr };
        // To speed up merging of same regions.
        const VolumeRegion  *prev_same_region { nullptr };
    };

    struct PaintedRegion
    {
        // 1-based extruder identifier.
        unsigned int     extruder_id;
        // Index of a parent VolumeRegion.
        int              parent { -1 };
        // Pointer to PrintObjectRegions::all_regions.
        PrintRegion     *region { nullptr };
    };

    struct LayerRangeRegions;
    struct FuzzySkinPaintedRegion
    {
        enum class ParentType { VolumeRegion, PaintedRegion };

        ParentType   parent_type { ParentType::VolumeRegion };
        // Index of a parent VolumeRegion or PaintedRegion.
        int          parent { -1 };
        // Pointer to PrintObjectRegions::all_regions.
        PrintRegion *region { nullptr };

        PrintRegion *parent_print_object_region(const LayerRangeRegions &layer_range) const;
        int          parent_print_object_region_id(const LayerRangeRegions &layer_range) const;
    };

    // One slice over the PrintObject (possibly the whole PrintObject) and a list of ModelVolumes and their bounding boxes
    // possibly clipped by the layer_height_range.
    struct LayerRangeRegions
    {
        t_layer_height_range        layer_height_range;
        // Config of the layer range, null if there is just a single range with no config override.
        // Config is owned by the associated ModelObject.
        const DynamicPrintConfig*   config { nullptr };
        // Volumes sorted by ModelVolume::id().
        std::vector<VolumeExtents>  volumes;

        // Sorted in the order of their source ModelVolumes, thus reflecting the order of region clipping, modifier overrides etc.
        std::vector<VolumeRegion>   volume_regions;
        std::vector<PaintedRegion>  painted_regions;
        std::vector<FuzzySkinPaintedRegion> fuzzy_skin_painted_regions;

        bool has_volume(const ObjectID id) const {
            auto it = lower_bound_by_predicate(this->volumes.begin(), this->volumes.end(), [id](const VolumeExtents &l) { return l.volume_id < id; });
            return it != this->volumes.end() && it->volume_id == id;
        }
    };

    std::vector<std::unique_ptr<PrintRegion>>   all_regions;
    std::vector<LayerRangeRegions>              layer_ranges;
    // Transformation of this ModelObject into one of the associated PrintObjects (all PrintObjects derived from a single modelObject differ by a Z rotation only).
    // This transformation is used to calculate VolumeExtents.
    Transform3d                                 trafo_bboxes;
    std::vector<ObjectID>                       cached_volume_ids;

    void ref_cnt_inc() { ++ m_ref_cnt; }
    void ref_cnt_dec() { if (-- m_ref_cnt == 0) delete this; }
    void clear() {
        all_regions.clear();
        layer_ranges.clear();
        cached_volume_ids.clear();
    }

private:
    friend class PrintObject;
    // Number of PrintObjects generated from the same ModelObject and sharing the regions.
    // ref_cnt could only be modified by the main thread, thus it does not need to be atomic.
    size_t                                      m_ref_cnt{ 0 };
};

class PrintObject : public PrintObjectBaseWithState<Print, PrintObjectStep, posCount>
{
private: // Prevents erroneous use by other classes.
    typedef PrintObjectBaseWithState<Print, PrintObjectStep, posCount> Inherited;

public:
    // Size of an object: XYZ in scaled coordinates. The size might not be quite snug in XY plane.
    const Vec3crd&               size() const			{ return m_size; }
    const PrintObjectConfig&     config() const         { return m_config; }
    void                         configBrimWidth(double m)      {m_config.brim_width.value = m; }
    void                         report_step_warning(
        PrintObjectStep step, PrintStateBase::WarningLevel warning_level, const std::string &message,
        PrintStateBase::SlicingNotificationType message_id = PrintStateBase::SlicingDefaultNotification,
        const std::string &opt_key = {})
    {
        this->step_add_warning(step, warning_level, message, message_id, opt_key);
    }
    ConstLayerPtrsAdaptor        layers() const         { return ConstLayerPtrsAdaptor(&m_layers); }
    ConstSupportLayerPtrsAdaptor support_layers() const { return ConstSupportLayerPtrsAdaptor(&m_support_layers); }
    const Transform3d&           trafo() const          { return m_trafo; }
    // Trafo with the center_offset() applied after the transformation, to center the object in XY before slicing.
    Transform3d                  trafo_centered() const
        { Transform3d t = this->trafo(); t.pretranslate(Vec3d(- unscale<double>(m_center_offset.x()), - unscale<double>(m_center_offset.y()), 0)); return t; }
    const PrintInstances&        instances() const      { return m_instances; }
    PrintInstances &instances() { return m_instances; }
    bool                         belt()const { return is_belt;}
    void                         set_belt(bool _belt) { is_belt = _belt; }
    // Whoever will get a non-const pointer to PrintObject will be able to modify its layers.
    LayerPtrs&                   layers()               { return m_layers; }
    SupportLayerPtrs&            support_layers()       { return m_support_layers; }

    template<typename PolysType>
    static void remove_bridges_from_contacts(
        const Layer* lower_layer,
        const Layer* current_layer,
        float extrusion_width,
        PolysType* overhang_regions,
        float max_bridge_length = scale_(10),
        bool break_bridge=false);

    // Bounding box is used to align the object infill patterns, and to calculate attractor for the rear seam.
    // The bounding box may not be quite snug.
    BoundingBox                  bounding_box() const   { return BoundingBox(Point(- m_size.x() / 2, - m_size.y() / 2), Point(m_size.x() / 2, m_size.y() / 2)); }
    // Height is used for slicing, for sorting the objects by height for sequential printing and for checking vertical clearence in sequential print mode.
    // The height is snug.
    coord_t 				     height() const         { return m_size.z(); }
    double                      max_z() const         { return m_max_z; }
    // Centering offset of the sliced mesh from the scaled and rotated mesh of the model.
    const Point& 			     center_offset() const  { return m_center_offset; }

    // BBS
    void generate_support_preview();
    const std::vector<VolumeSlices>& firstLayerObjSlice() const { return firstLayerObjSliceByVolume; }
    std::vector<VolumeSlices>& firstLayerObjSliceMod() { return firstLayerObjSliceByVolume; }
    const std::vector<groupedVolumeSlices>& firstLayerObjGroups() const { return firstLayerObjSliceByGroups; }
    std::vector<groupedVolumeSlices>& firstLayerObjGroupsMod() { return firstLayerObjSliceByGroups; }

    bool                         has_brim() const       {
        return ((this->config().brim_type != btNoBrim && this->config().brim_width.value > 0.) || this->config().brim_type == btAutoBrim)
            && ! this->has_raft();
    }

    // BBS
    const ExtrusionEntityCollection& object_skirt() const {
        return m_skirt;
    }

    // This is the *total* layer count (including support layers)
    // this value is not supposed to be compared with Layer::id
    // since they have different semantics.
    size_t 			total_layer_count() const { return this->layer_count() + this->support_layer_count(); }
    size_t 			layer_count() const { return m_layers.size(); }
    void 			clear_layers();
    void analyze_independent_islands();
    void analyze_support_risk();
    const std::shared_ptr<const SupportRisk::Analysis>& support_risk_analysis() const { return m_support_risk_analysis; }
    const std::shared_ptr<const IndependentIslands::Analysis>& independent_island_analysis() const
        { return m_independent_island_analysis; }
    const Layer* 	get_layer(int idx) const { return m_layers[idx]; }
    Layer* 			get_layer(int idx) 		 { return m_layers[idx]; }
    // Get a layer exactly at print_z.
    const Layer*	get_layer_at_printz(coordf_t print_z) const;
    Layer*			get_layer_at_printz(coordf_t print_z);
    // Get a layer approximately at print_z.
    const Layer*	get_layer_at_printz(coordf_t print_z, coordf_t epsilon) const;
    Layer*			get_layer_at_printz(coordf_t print_z, coordf_t epsilon);
    int             get_layer_idx_get_printz(coordf_t print_z, coordf_t epsilon);
    // BBS
    const Layer*    get_layer_at_bottomz(coordf_t bottom_z, coordf_t epsilon) const;
    Layer*          get_layer_at_bottomz(coordf_t bottom_z, coordf_t epsilon);

    // Get the first layer approximately bellow print_z.
    const Layer*	get_first_layer_bellow_printz(coordf_t print_z, coordf_t epsilon) const;

    // print_z: top of the layer; slice_z: center of the layer.
    Layer*          add_layer(int id, coordf_t height, coordf_t print_z, coordf_t slice_z, float outer_perimeter_width = 0.f);

    // BBS
    SupportLayer* add_tree_support_layer(int id, coordf_t height, coordf_t print_z, coordf_t slice_z);
    std::shared_ptr<TreeSupportData> alloc_tree_support_preview_cache();
    void clear_tree_support_preview_cache() { m_tree_support_preview_cache.reset(); }

    // Local-Z dithering plan for mixed filaments
    const std::vector<LocalZInterval>& local_z_intervals() const { return m_local_z_intervals; }
    const std::vector<SubLayerPlan>&   local_z_sublayer_plan() const { return m_local_z_sublayer_plan; }
    void set_local_z_plan(std::vector<LocalZInterval> intervals, std::vector<SubLayerPlan> sublayers)
    {
        m_local_z_intervals = std::move(intervals);
        m_local_z_sublayer_plan = std::move(sublayers);
    }
    void clear_local_z_plan()
    {
        m_local_z_intervals.clear();
        m_local_z_sublayer_plan.clear();
    }

    size_t          support_layer_count() const { return m_support_layers.size(); }
    void            clear_support_layers();
    SupportLayer*   get_support_layer(int idx) { return m_support_layers[idx]; }
    const SupportLayer* get_support_layer_at_printz(coordf_t print_z, coordf_t epsilon) const;
    SupportLayer*   get_support_layer_at_printz(coordf_t print_z, coordf_t epsilon);
    SupportLayer*   add_support_layer(int id, int interface_id, coordf_t height, coordf_t print_z);
    SupportLayerPtrs::iterator insert_support_layer(SupportLayerPtrs::iterator pos, size_t id, size_t interface_id, coordf_t height, coordf_t print_z, coordf_t slice_z);

    // Initialize the layer_height_profile from the model_object's layer_height_profile, from model_object's layer height table, or from slicing parameters.
    // Returns true, if the layer_height_profile was changed.
    std::vector<coordf_t> slicing_layer_height_profile() const;
    static bool     update_layer_height_profile(const ModelObject &model_object, const SlicingParameters &slicing_parameters, std::vector<coordf_t> &layer_height_profile);

    // Collect the slicing parameters, to be used by variable layer thickness algorithm,
    // by the interactive layer height editor and by the printing process itself.
    // The slicing parameters are dependent on various configuration values
    // (layer height, first layer height, raft settings, print nozzle diameter etc).
    const SlicingParameters&    slicing_parameters() const { return m_slicing_params; }
    // Orca: XYZ shrinkage compensation has introduced the const Vec3d &object_shrinkage_compensation parameter to the function below
    static SlicingParameters    slicing_parameters(const DynamicPrintConfig &full_config, const ModelObject &model_object, float object_max_z, const Vec3d &object_shrinkage_compensation);

    size_t                      num_printing_regions() const throw() { return m_shared_regions->all_regions.size(); }
    const PrintRegion&          printing_region(size_t idx) const throw() { return *m_shared_regions->all_regions[idx].get(); }
    //FIXME returing all possible regions before slicing, thus some of the regions may not be slicing at the end.
    std::vector<std::reference_wrapper<const PrintRegion>> all_regions() const;
    const PrintObjectRegions*   shared_regions() const throw() { return m_shared_regions; }
    // Internal scratch geometry never inherits device purge-fill planning.
    bool                        is_detached_model_geometry() const { return m_detached_model_geometry; }

    bool                        has_support()           const { return m_config.enable_support || m_config.enforce_support_layers > 0; }
    bool                        has_raft()              const { return m_config.raft_layers > 0; }
    bool                        has_support_material()  const { return this->has_support() || this->has_raft(); }
    // Checks if the model object is painted using the multi-material painting gizmo.
    bool                        is_mm_painted()         const { return this->model_object()->is_mm_painted(); }
    // Checks if the model object is painted using the fuzzy skin painting gizmo.
    bool                        is_fuzzy_skin_painted() const { return this->model_object()->is_fuzzy_skin_painted(); }

    // returns 0-based indices of extruders used to print the object (without brim, support and other helper extrusions)
    std::vector<unsigned int>   object_extruders() const;

    // Prepared slicing geometry is immutable for the current posSlice lifecycle.
    const PreparedLayerSchedule& prepare_layer_schedule();
    const PreparedLayerSchedule* prepared_layer_schedule() const { return m_prepared_layer_schedule ? &*m_prepared_layer_schedule : nullptr; }
    const ZaaObjectSliceDecision& ensure_zaa_slice_decision();
    const ZaaObjectSliceDecision& zaa_slice_decision() const;
    // Resolves by physical layer bounds, not Layer::id(), because empty bottom
    // layers may be removed and their remaining IDs renumbered after slicing.
    const ZaaLayerGeometry* zaa_layer_geometry(const Layer& layer) const;
    bool zaa_layer_uses_offset_plane(const Layer& layer) const;
    size_t zaa_active_layer_count() const;
    void publish_slice_warnings();
    void reset_zaa_slice_state();

    // Called by make_perimeters()
    void slice();

    // Helpers to slice support enforcer / blocker meshes by the support generator.
    std::vector<Polygons>       slice_support_volumes(const ModelVolumeType model_volume_type) const;
    std::vector<Polygons>       slice_support_blockers() const { return this->slice_support_volumes(ModelVolumeType::SUPPORT_BLOCKER); }
    std::vector<Polygons>       slice_support_enforcers() const { return this->slice_support_volumes(ModelVolumeType::SUPPORT_ENFORCER); }

    // Helpers to project custom facets on slices
    void project_and_append_custom_facets(bool seam, EnforcerBlockerType type, std::vector<Polygons>& expolys, std::vector<std::pair<Vec3f,Vec3f>>* vertical_points=nullptr) const;

    //BBS
    BoundingBox get_first_layer_bbox(float& area, float& layer_height, std::string& name);
    void         get_certain_layers(float start, float end, std::vector<LayerPtrs> &out, std::vector<BoundingBox> &boundingbox_objects);
    std::vector<Point> get_instances_shift_without_plate_offset();
    PrintObject* get_shared_object() const { return m_shared_object; }
    // Native support may share geometry while model regions remain independent.
    PrintObject* get_shared_support_object() const { return m_shared_support_object ? m_shared_support_object : m_shared_object; }
    void set_shared_support_object(PrintObject* object);
    void copy_support_layers_from_shared_object();
    void         set_shared_object(PrintObject *object);
    void         clear_shared_object();
    void         copy_layers_from_shared_object();
    void         copy_sliced_layers_and_perimeters(const PrintObject& source);
    void         copy_layers_overhang_from_shared_object();

    // BBS: Boundingbox of the first layer
    BoundingBox                 firstLayerObjectBrimBoundingBox;

    // BBS: returns 1-based indices of extruders used to print the first layer wall of objects
    std::vector<int>            object_first_layer_wall_extruders;
    bool             has_variable_layer_heights = false;
    bool             has_variable_section() const
    {
        return is_step_done(posPrepareInfill) &&
            (m_shared_object ? m_shared_object->has_variable_section() : m_has_variable_section);
    }

    // SoftFever
    size_t get_id() const { return m_id; }
    void set_id(size_t id) { m_id = id; }

  private:
    // to be called from Print only.
    friend class Print;
    // Caller holds the print state mutex; no other worker may mutate these layers.
    void clear_shared_object_unguarded();
    friend class MultiDiameter::ModelPlanning::SurfaceWorkspace;
    friend class MultiDiameter::ExecutionModelWorkspace;
    friend class MultiDiameter::SupportPlanningWorkspace;
    struct DetachedSurfaceTag {};
    // Internal geometry-only scratch object; never calls set_instances or changes live print state.
    PrintObject(const PrintObject &source, DetachedSurfaceTag, const std::vector<size_t> &source_regions);
    bool                                    is_belt      = false;
	PrintObject(Print* print, ModelObject* model_object, const Transform3d& trafo, PrintInstances&& instances);
	~PrintObject();

    void                    config_apply(const ConfigBase &other, bool ignore_nonexistent = false) { m_config.apply(other, ignore_nonexistent); }
    void                    config_apply_only(const ConfigBase &other, const t_config_option_keys &keys, bool ignore_nonexistent = false) { m_config.apply_only(other, keys, ignore_nonexistent); }
    PrintBase::ApplyStatus  set_instances(PrintInstances &&instances);
    // Invalidates the step, and its depending steps in PrintObject and Print.
    bool                    invalidate_step(PrintObjectStep step);
    // Invalidates a stale posSlice cache without regenerating the already frozen ZAA state.
    void                    invalidate_slice_cache_preserving_zaa_state();
    // Invalidates all PrintObject and Print steps.
    bool                    invalidate_all_steps();
    // Invalidate steps based on a set of parameters changed.
    // It may be called for both the PrintObjectConfig and PrintRegionConfig.
    bool                    invalidate_state_by_config_options(
        const ConfigOptionResolver &old_config, const ConfigOptionResolver &new_config, const std::vector<t_config_option_key> &opt_keys);
    // If ! m_slicing_params.valid, recalculate.
    void                    update_slicing_parameters();
    std::vector<coordf_t>   nominal_layer_boundaries();
    PreparedLayerSchedule   schedule_from_layer_boundaries(const std::vector<coordf_t> &layers) const;
    SlicingParameters       compute_slicing_parameters(double single_diameter_layering_nozzle) const;

    static PrintObjectConfig object_config_from_model_object(
        const PrintObjectConfig &default_object_config, const ModelObject &object,
        size_t num_extruders, const std::vector<int> &process_variant_source_indices = {},
        const DynamicPrintConfig *process_variant_context = nullptr);

private:
    void make_perimeters();
    void prepare_infill();
    void infill();
    void ironing();
    void rebuild_lockedzag_infill_after_skin_replan();
    void rebuild_lockedzag_layers(const LayerPtrs& layers);
    void generate_support_material();
    // Support temporarily uses original Texture Mapping V2 layer geometry.
    // This stage must not run concurrently with other consumers of the layers.
    bool uses_unmodulated_support_geometry() const;
    void estimate_curled_extrusions();
    void simplify_extrusion_path();
    size_t zaa_path_plan_sample_count() const;
    void build_zaa_path_plans_flattened(const ZaaPathPlanningProgress *progress);

    void slice_volumes();
    void trim_empty_top_layers();
    LayerPtrs create_layers_from_prepared_schedule();
    //BBS
    ExPolygons _shrink_contour_holes(double contour_delta, double hole_delta, const ExPolygons& polys) const;
    // BBS
    void detect_overhangs_for_lift(bool report_status = true);
    void clear_overhangs_for_lift();

   void _transform_hole_to_polyholes();

    // Has any support (not counting the raft).
    void detect_surfaces_type();
    void process_external_surfaces();
    void discover_vertical_shells();
    void bridge_over_infill();
    void detect_variable_section();
    void clip_fill_surfaces();
    void discover_horizontal_shells();
    void combine_infill();
    void _generate_support_material();
    std::pair<FillAdaptive::OctreePtr, FillAdaptive::OctreePtr> prepare_adaptive_infill_data(
        const std::vector<std::pair<const Surface*, float>>& surfaces_w_bottom_z) const;
    FillLightning::GeneratorPtr prepare_lightning_infill_data();

    // BBS
    SupportNecessaryType is_support_necessary();
    void merge_layer_node(const size_t layer_id, int& max_merged_id, std::map<int, std::vector<std::pair<int, int>>>& node_record);
    // XYZ in scaled coordinates
    Vec3crd									m_size;
    double                                  m_max_z;
    PrintObjectConfig                       m_config;
    // Translation in Z + Rotation + Scaling / Mirroring.
    Transform3d                             m_trafo = Transform3d::Identity();
    // Slic3r::Point objects in scaled G-code coordinates
    std::vector<PrintInstance>              m_instances;
    // The mesh is being centered before thrown to Clipper, so that the Clipper's fixed coordinates require less bits.
    // This is the adjustment of the  the Object's coordinate system towards PrintObject's coordinate system.
    Point                                   m_center_offset;

    // Object split into layer ranges and regions with their associated configurations.
    // Shared among PrintObjects created for the same ModelObject.
    PrintObjectRegions                     *m_shared_regions { nullptr };

    SlicingParameters                       m_slicing_params;
    bool                                    m_detached_model_geometry = false;
    std::optional<PreparedLayerSchedule>    m_prepared_layer_schedule;
    std::optional<ZaaObjectSliceDecision>   m_zaa_slice_decision;
    // Maps final Layer objects to immutable prepared-plan indices. This stays
    // valid if empty bottom layers are removed and Layer::id() is renumbered.
    mutable std::map<const Layer*, size_t>   m_zaa_layer_geometry_index_by_layer;
    bool                                    m_zaa_incompatibility_warning_published{false};
    bool                                    m_has_variable_section{false};
    // Valid only for the current owned support generation. Empty evidence can be a valid result.
    bool                                    m_support_receiver_metadata_collected{false};
    LayerPtrs                               m_layers;
    std::shared_ptr<const IndependentIslands::Analysis> m_independent_island_analysis;
    std::shared_ptr<const SupportRisk::Analysis> m_support_risk_analysis;
    SupportLayerPtrs                        m_support_layers;
    // BBS
    std::shared_ptr<TreeSupportData>        m_tree_support_preview_cache;

        // Local-Z dithering plan for height-based mixed filament optimization
    std::vector<LocalZInterval>             m_local_z_intervals;
    std::vector<SubLayerPlan>               m_local_z_sublayer_plan;

    // this is set to true when LayerRegion->slices is split in top/internal/bottom
    // so that next call to make_perimeters() performs a union() before computing loops
    bool                    				m_typed_slices = false;

    std::pair<FillAdaptive::OctreePtr, FillAdaptive::OctreePtr> m_adaptive_fill_octrees;
    FillLightning::GeneratorPtr m_lightning_generator;

    // OpenVDB SDF grid for FillField (field-driven infill)
    std::shared_ptr<void> m_field_sdf_grid;
public:
    void* field_sdf_grid_ptr() const { return m_field_sdf_grid.get(); }
private:

    std::vector < VolumeSlices >            firstLayerObjSliceByVolume;
    std::vector<groupedVolumeSlices>        firstLayerObjSliceByGroups;

    // BBS: per object skirt
    ExtrusionEntityCollection               m_skirt;

    PrintObject*                            m_shared_object{ nullptr };
    PrintObject*                            m_shared_support_object{ nullptr };

    SupportNecessaryType    m_cache_support_necessary = SupportNecessaryType::NoNeedSupp;
    // SoftFever
    // 
    // object id
    size_t               m_id;
    void apply_conical_overhang();

    bool m_has_support_outside = false;

 public:
    bool has_support_message() { return m_cache_support_necessary != SupportNecessaryType::NoNeedSupp; }
    //BBS: When printing multi-material objects, this settings will make slicer to clip the overlapping object parts one by the other.
    //(2nd part will be clipped by the 1st, 3rd part will be clipped by the 1st and 2nd etc).
    // This was a per-object setting and now we default enable it.
    static bool clip_multipart_objects;
    static bool infill_only_where_needed;

    bool has_support_outside() const { return m_has_support_outside; }
    void set_has_support_outside(bool value) { m_has_support_outside = value; }
};

struct FakeWipeTower
{
    // generate fake extrusion
    Vec2f pos;
    float width;
    float height = - FLT_MAX;
    float layer_height;
    float depth;
    std::vector<std::pair<float, float>> z_and_depth_pairs;
    float brim_width;
    float rotation_angle;
    float cone_angle;
    Vec2d plate_origin;

    void set_fake_extrusion_data(Vec2f p, float w, float h, float lh, float d, float bd, Vec2d o)
    {
        pos          = p;
        width        = w;
        height       = h;
        layer_height = lh;
        depth        = d;
        brim_width   = bd;
        plate_origin = o;
    }
    void set_fake_extrusion_data(const Vec2f& p, float w, float h, float lh, float d, const std::vector<std::pair<float, float>>& zad, float bd, float ra, float ca, const Vec2d& o)
    {
        pos = p;
        width = w;
        height = h;
        layer_height = lh;
        depth = d;
        z_and_depth_pairs = zad;
        brim_width = bd;
        rotation_angle = ra;
        cone_angle = ca;
        plate_origin = o;
    }
    void set_pos(Vec2f p) { pos = p; }
    void set_pos_and_rotation(const Vec2f& p, float rotation) { pos = p; rotation_angle = rotation; }
    void update_angle(float _angle) { rotation_angle = _angle; }

    std::vector<ExtrusionPaths> getFakeExtrusionPathsFromWipeTower() const;

    std::vector<ExtrusionPaths> getFakeExtrusionPathsFromWipeTower2() const;
};

// Orthogonal to Print's other warnings. Only Outside prevents a slice.
struct WipeTowerBedCheck
{
    enum class State { NoTower, Pending, Fits, Risk, Outside };
    enum class Basis { None, Minimum, Estimate, Expansion, Actual };
    enum class Boundary { Left, Right, Front, Back, Outline, Exclusion };
    State state = State::NoTower;
    Basis basis = Basis::None;
    Boundary boundary = Boundary::Outline;
    double distance_mm = 0.; // Largest overrun in plate coordinates.
    Vec2d overlap_mm = Vec2d::Zero(); // Extents for cutouts and exclusions.
    std::string message() const;
};

// Pre-slice envelope in tower-local coordinates. Keep the anchor unchanged when
// ribs or a cone extend outside the nominal rectangular body.
struct WipeTowerPreview
{
    Vec3d size = Vec3d::Zero();
    Vec2d offset = Vec2d::Zero();
    double brim_width = 0.;
    Polygon deposited_footprint; // Tower-local hull of all finalized mixed-diameter paths.
    TriangleMesh tower_mesh;
    TriangleMesh brim_mesh;
    // Body width excludes ribs. The mesh bounds include them.
    double body_width = 0.;
    bool common_shell = false;
    enum class Source { Empty, Pending, NativeEstimate, MixedEstimate, Actual };
    Source source = Source::Empty;
    // Cache both local hulls so dragging the tower only transforms their coordinates.
    Polygon estimated_hull;
    Polygon potential_hull;
    // Local projections preserve holes and recesses for bed cutouts/exclusions.
    ExPolygons projected_area; // Deposited paths for Actual, sampled sections for MixedEstimate.
    ExPolygons potential_area;
    Polygon minimum_hull; // Guaranteed extent only. Never use its interior to reject a cutout.
    WipeTowerBedCheck check_bed(const PrintConfig& config, int plate_index) const;
    Polygon potential_footprint(double rotation_degrees = 0., const Vec2d& position = Vec2d::Zero()) const;
    Polygon footprint(double rotation_degrees = 0., const Vec2d& position = Vec2d::Zero()) const;
};

// A recommendation belongs to one failed execution. Never attach it to the
// reusable local mesh, which survives manual moves, rotation and undo.
struct WipeTowerRelocation
{
    std::weak_ptr<const WipeTowerPreview> preview;
    int plate_index;
    Vec3d plate_origin;
    double rotation;
    Vec2d from, to;

    // Query placed source extrusions in the candidate's plate-local window.
    using Obstacles = std::function<bool(const BoundingBox&, ExPolygons&)>;
    static std::shared_ptr<const WipeTowerRelocation> find(const PrintConfig& config, int plate,
        const Vec3d& origin, const std::shared_ptr<const WipeTowerPreview>& actual, const Obstacles& obstacles);
    bool matches(const Print& print) const;
};

struct WipeTowerPlacementError : SlicingError
{
    WipeTowerPlacementError(const std::string& message, int version, std::shared_ptr<const WipeTowerRelocation> move)
        : SlicingError(message), input_version(version), suggestion(std::move(move)) {}
    int input_version;
    std::shared_ptr<const WipeTowerRelocation> suggestion;
};

// Value snapshot for estimating local geometry without reading a live Print or Model.
struct WipeTowerPreviewInput
{
    PrintConfig config;
    size_t filaments_count;
    double layer_height;
    double height;
    std::vector<unsigned int> physical_filament_ids;

    // Only the snapshot builder reads live objects. Stack entries are (bottom Z, 1-based tool).
    // Empty means that overlapping roles, supports or painting leave the order unknown.
    WipeTowerPolicy::Route route = WipeTowerPolicy::Route::Inactive;
    double print_flow_ratio = 1.;
    std::vector<std::pair<double, unsigned>> stack;
    bool confirmed_stack_change = false; // No hard bound from order or bounding boxes alone.
    // Instances that can finish sparse infill together at the top shell.
    struct FillTransition {
        size_t copies = 0;
        unsigned wall = 0, sparse = 0, solid = 0; // 1-based
        int top_layers = 0;
        bool has_modifiers = false;
        bool staggered_tops = false;
        bool grouped_shell = false;
        bool operator==(const FillTransition &rhs) const {
            return copies == rhs.copies && wall == rhs.wall && sparse == rhs.sparse &&
                   solid == rhs.solid && top_layers == rhs.top_layers &&
                   has_modifiers == rhs.has_modifiers && staggered_tops == rhs.staggered_tops &&
                   grouped_shell == rhs.grouped_shell;
        }
    } fill_transition;
    ToolOrdering::PreviewMixedGroups mixed_sublayer_groups;
    void set_mixed_sublayer_groups(const DynamicPrintConfig& profile, const MixedFilamentManager& mixed,
                                   const std::vector<unsigned>& logical_ids);
    void prepare_for_plate(const DynamicPrintConfig& profile, const std::map<unsigned, double>& physical_max_z,
                           double max_layer_height, bool custom_toolchanges,
                           const std::vector<const ModelInstance*>& stack_candidates, const Print* applied = nullptr);
    WipeTowerPolicy::Route planning_route() const;
    bool empty() const;
    WipeTowerPreview estimate() const;
};

using WipeTowerPreviewLookup = std::function<std::shared_ptr<const WipeTowerPreview>(WipeTowerPreviewInput)>;

struct WipeTowerData
{
    struct WipeTowerMeshData
    {
        Polygon      bottom;
        TriangleMesh real_wipe_tower_mesh;
        TriangleMesh real_brim_mesh;
    };
    // Following section will be consumed by the GCodeGenerator.
    // Tool ordering of a non-sequential print has to be known to calculate the wipe tower.
    // Cache it here, so it does not need to be recalculated during the G-code generation.
    ToolOrdering                                         &tool_ordering;
    // Cache of tool changes per print layer.
    std::unique_ptr<std::vector<WipeTower::ToolChangeResult>> priming;
    std::vector<std::vector<WipeTower::ToolChangeResult>> tool_changes;
    std::unique_ptr<WipeTower::ToolChangeResult>          final_purge;
    std::vector<float>                                    used_filament;
    int                                                   number_of_toolchanges;

    // Depth of the wipe tower to pass to GLCanvas3D for exact bounding box:
    float                                                 depth;
    std::vector<std::pair<float, float>>                  z_and_depth_pairs;
    float                                                 brim_width;
    float                                                 height;
    BoundingBoxf                                          bbx; // including brim
    Polygon                                               stable_cone;
    std::optional<WipeTowerMeshData>                      wipe_tower_mesh_data;

    bool single_color_time_flush = false;

    void clear() {
        single_color_time_flush = false;
        priming.reset(nullptr);
        tool_changes.clear();
        final_purge.reset(nullptr);
        used_filament.clear();
        number_of_toolchanges = -1;
        depth = 0.f;
        brim_width = 0.f;
    }

    void construct_mesh(float width, float depth, float height, float brim_width, bool is_stable_cone_wipe_tower, const Polygon& brim, const std::map<float, Polylines>* outer_wall = nullptr);

private:
	// Only allow the WipeTowerData to be instantiated internally by Print, 
	// as this WipeTowerData shares reference to Print::m_tool_ordering.
	friend class Print;
	WipeTowerData(ToolOrdering &tool_ordering) : tool_ordering(tool_ordering) { clear(); }
	WipeTowerData(const WipeTowerData & /* rhs */) = delete;
	WipeTowerData &operator=(const WipeTowerData & /* rhs */) = delete;
};

struct PrintStatistics
{
    PrintStatistics() { clear(); }
    std::string                     estimated_normal_print_time;
    std::string                     estimated_silent_print_time;
    double                          total_used_filament;
    double                          total_extruded_volume;
    double                          total_cost;
    // Machine cost: print time * printer hourly rate (config "time_cost"), 0 when unset. See #630.
    double                          machine_cost;
    int                             total_toolchanges;
    // External purge visits selected by the native no-tower algorithm.
    size_t                          no_tower_external_flush_count;
    double                          total_weight;
    double                          total_wipe_tower_cost;
    double                          total_wipe_tower_filament;
    unsigned int                    initial_tool;
    unsigned int                    total_layer_count;
    std::map<size_t, double>        filament_stats;

    // Config with the filled in print statistics.
    DynamicConfig           config() const;
    // Config with the statistics keys populated with placeholder strings.
    static DynamicConfig    placeholders();
    // Replace the print statistics placeholders in the path.
    std::string             finalize_output_path(const std::string &path_in) const;

    void clear() {
        total_used_filament    = 0.;
        total_extruded_volume  = 0.;
        total_cost             = 0.;
        machine_cost           = 0.;
        total_toolchanges      = 0;
        no_tower_external_flush_count = 0;
        total_weight           = 0.;
        total_wipe_tower_cost  = 0.;
        total_wipe_tower_filament = 0.;
        initial_tool           = 0;
        total_layer_count      = 0;
        filament_stats.clear();
    }
    static const std::string FilamentUsedG;
    static const std::string FilamentUsedGMask;
    static const std::string TotalFilamentUsedG;
    static const std::string TotalFilamentUsedGMask;
    static const std::string TotalFilamentUsedGValueMask;
    static const std::string FilamentUsedCm3;
    static const std::string FilamentUsedCm3Mask;
    static const std::string FilamentUsedMm;
    static const std::string FilamentUsedMmMask;
    static const std::string FilamentCost;
    static const std::string FilamentCostMask;
    static const std::string TotalFilamentCost;
    static const std::string TotalFilamentCostMask;
    static const std::string TotalFilamentCostValueMask;
    static const std::string TotalFilamentUsedWipeTower;
    static const std::string TotalFilamentUsedWipeTowerValueMask;
    
};

typedef std::vector<PrintObject*>       PrintObjectPtrs;
typedef std::vector<const PrintObject*> ConstPrintObjectPtrs;
class ConstPrintObjectPtrsAdaptor : public ConstVectorOfPtrsAdaptor<PrintObject> {
    friend Print;
    ConstPrintObjectPtrsAdaptor(const PrintObjectPtrs *data) : ConstVectorOfPtrsAdaptor<PrintObject>(data) {}
};

typedef std::vector<PrintRegion*>       PrintRegionPtrs;
/*
typedef std::vector<const PrintRegion*> ConstPrintRegionPtrs;
class ConstPrintRegionPtrsAdaptor : public ConstVectorOfPtrsAdaptor<PrintRegion> {
    friend Print;
    ConstPrintRegionPtrsAdaptor(const PrintRegionPtrs *data) : ConstVectorOfPtrsAdaptor<PrintRegion>(data) {}
};
*/

// The complete print tray with possibly multiple objects.
class Print : public PrintBaseWithState<PrintStep, psCount>
{
private: // Prevents erroneous use by other classes.
    typedef PrintBaseWithState<PrintStep, psCount> Inherited;
    // Bool indicates if supports of PrintObject are top-level contour.
    typedef std::pair<PrintObject *, bool>         PrintObjectInfo;

public:
    Print();
	virtual ~Print();

	PrinterTechnology	technology() const noexcept override { return ptFFF; }

    // Methods, which change the state of Print / PrintObject / PrintRegion.
    // The following methods are synchronized with process() and export_gcode(),
    // so that process() and export_gcode() may be called from a background thread.
    // In case the following methods need to modify data processed by process() or export_gcode(),
    // a cancellation callback is executed to stop the background processing before the operation.
    void                clear() override;
    bool                empty() const override { return m_objects.empty(); }
    // List of existing PrintObject IDs, to remove notifications for non-existent IDs.
    std::vector<ObjectID> print_object_ids() const override;

    ApplyStatus         apply(const Model &model, DynamicPrintConfig config) override;

    void                process(long long *time_cost_with_cache = nullptr, bool use_cache = false) override;
    // Free previous-slice layer/support data that will be rebuilt. Slicing thread only.
    void                release_previous_slice_memory();

    bool PreSliceForDetermineSupport(long long* time_cost_with_cache, bool use_cache);

    // Build G-code and start asynchronous publication; return the destination path.
    // If preview_data is not null, the preview_data is filled in for the G-code visualization (not used by the command line Slic3r).
    std::string         export_gcode(const std::string& path_template, GCodeProcessorResult* result, ThumbnailsGeneratorCallback thumbnail_cb = nullptr, PlateObjectBitmapGeneratorCallback plate_object_bitmap_cb = nullptr, const MultiDiameter::PreparedExecutionInput* execution_input = nullptr,
                                     MultiDiameter::ObjectPathConflictPolicy conflict_policy = MultiDiameter::ObjectPathConflictPolicy::Reject);
    // Explicit engineering entry: consumes already prepared tasks, never selected by a preset.
    std::string export_gcode_with_execution_plan(const std::string& path, const MultiDiameter::PreparedExecutionInput& input, GCodeProcessorResult* result = nullptr)
        { return export_gcode(path, result, nullptr, nullptr, &input); }
    // export_gcode returns with completed preview data and a possibly pending file.
    // File consumers must wait; only successful publication marks psGCodeExport done.
    void start_gcode_write(std::shared_ptr<const std::string> text, const std::string &path);
    void start_gcode_write(std::shared_ptr<const GCodeExportPieces> pieces, const std::string &path);
    void wait_for_gcode_write(bool complete_export = true);
    void cancel_gcode_write() noexcept;

    //return 0 means successful
    int                 export_cached_data(const std::string& dir_path, bool with_space=false);
    int                 load_cached_data(const std::string& directory);

    // methods for handling state
    bool                is_step_done(PrintStep step) const { return Inherited::is_step_done(step); }
    // Returns true if an object step is done on all objects and there's at least one object.
    bool                is_step_done(PrintObjectStep step) const;
    // Returns true if the last step was finished with success.
    bool                finished() const override { return this->is_step_done(psGCodeExport); }

    bool                has_infinite_skirt() const;
    bool                has_skirt() const;
    bool                has_brim() const;
    //BBS
    bool                has_auto_brim() const    {
        return std::any_of(m_objects.begin(), m_objects.end(), [](PrintObject* object) { return object->config().brim_type == btAutoBrim; });
    }

    // Returns an empty string if valid, otherwise returns an error message.
    StringObjectException validate(StringObjectException *warning = nullptr, Polygons* collison_polygons = nullptr, std::vector<std::pair<Polygon, float>>* height_polygons = nullptr) const override;
    // Preflight only: callers must perform full validation before starting any slicing task.
    StringObjectException validate(StringObjectException *warning, Polygons* collison_polygons,
                                   std::vector<std::pair<Polygon, float>>* height_polygons,
                                   bool before_filament_mapping) const;
    double              single_diameter_layering_nozzle() const { return m_single_diameter_layering_nozzle; }
    // One route for geometry, support, adhesion, tower, export and cache ownership.
    bool                uses_multi_diameter_execution() const;
    // A vase stays on one physical filament for the entire object, even on a mixed-diameter plate.
    bool                uses_per_object_vase_layering() const
        { return m_config.spiral_mode.value && is_multi_diameter_execution_candidate(m_config); }
    bool                uses_per_object_sequential_layering() const
        { return m_config.print_sequence.value == PrintSequence::ByObject && !m_config.spiral_mode.value &&
                 is_multi_diameter_execution_candidate(m_config); }
    bool                uses_per_object_layering() const
        { return uses_per_object_vase_layering() || uses_per_object_sequential_layering(); }
    unsigned int        sequential_filament(const PrintObject &object) const;
    WipeTowerPolicy::Plate wipe_tower_policy(bool mapping_pending) const;
    // No result until the requested preview is ready. The default synchronous
    // validator supplies its own estimate and always completes the checks.
    std::optional<StringObjectException> try_validate(StringObjectException* warning, Polygons* collison_polygons,
                                   std::vector<std::pair<Polygon, float>>* height_polygons,
                                   bool before_filament_mapping, const WipeTowerPreviewLookup& lookup,
                                   WipeTowerBedCheck* tower_check = nullptr) const;
    double              skirt_first_layer_height() const;
    Flow                brim_flow(const PrintObject *object = nullptr) const;
    Flow                skirt_flow(const PrintObject *object = nullptr) const;

    std::vector<unsigned int> object_used_extruders() const;
    bool                uses_gradient_mixed_filament() const;
    // Logical runtime IDs referenced by object regions/volumes/layer ranges,
    // excluding support and structured custom G-code.
    void collect_object_runtime_extruders(const PrintObject& object, std::vector<unsigned int>& extruders) const;
    std::vector<unsigned int> object_runtime_extruders() const;
    // Expand 0-based runtime IDs into a conservative, validated set of
    // 0-based physical machine tools before indexing any physical array.
    std::vector<unsigned int> physical_extruders_for_runtime(
        const std::vector<unsigned int> &runtime_extruders_0based) const;
    // Support roles accept Physical / FullSpectrum IDs, while Texture IDs are
    // path-local and rejected. ID 0 expands only to the supplied object tools.
    std::vector<unsigned int> physical_support_extruders_for_runtime(
        unsigned int runtime_id_1based,
        const std::vector<unsigned int> &automatic_physical_candidates_0based) const;
    // Scalar material properties are valid only when every resolved physical
    // component agrees; ambiguous virtual definitions fail fast.
    bool   filament_is_soluble_for_runtime(unsigned int runtime_id_1based) const;
    double support_nozzle_diameter_for_runtime(
        unsigned int runtime_id_1based,
        const std::vector<unsigned int> &automatic_physical_candidates_0based) const;
    // Physical 0-based object tools: conservative before posPerimeters;
    // afterwards Texture uses generated path overrides while the established
    // Physical and FullSpectrum behavior is unchanged.
    std::vector<unsigned int> object_extruders() const;
    std::vector<unsigned int> support_material_extruders() const;
    std::vector<unsigned int> extruders(bool conside_custom_gcode = false) const;
    std::vector<unsigned int> multi_filament_check_extruders() const;
    // Configured 1-based physical tools, safe while extrusion paths are being
    // generated: active FullSpectrum components and each Texture zone's palette.
    std::set<unsigned int> configured_physical_extruders() const;
    // Shared mode-query API: the same configured physical tools, without
    // traversing extrusion paths that parallel workers may be rebuilding.
    std::set<unsigned int> used_physical_extruders() const;
    size_t              used_physical_extruders_count() const;
    bool                prime_volume_uses_solid_skeleton(unsigned int new_extruder) const;
    bool                has_prime_volume_solid_skeleton() const;
    double              max_allowed_layer_height() const;
    bool                has_support_material() const;
    // Make sure the background processing has no access to this model_object during this call!
    void                auto_assign_extruders(ModelObject* model_object) const;

    const PrintConfig&          config() const { return m_config; }
    const PrintObjectConfig&    default_object_config() const { return m_default_object_config; }
    const PrintRegionConfig& default_region_config() const { return m_default_region_config; }
    const MixedFilamentManager& mixed_filament_manager() const { return m_mixed_filament_mgr; }
    MixedFilamentManager&       mixed_filament_manager()       { return m_mixed_filament_mgr; }
    const TextureMappingManager& texture_mapping_manager() const { return m_texture_mapping_mgr; }
    TextureMappingManager&       texture_mapping_manager()       { return m_texture_mapping_mgr; }
    ConstPrintObjectPtrsAdaptor objects() const { return ConstPrintObjectPtrsAdaptor(&m_objects); }
    bool                       has_variable_section() const;
    PrintObject*                get_object(size_t idx) { return const_cast<PrintObject*>(m_objects[idx]); }
    const PrintObject*          get_object(size_t idx) const { return m_objects[idx]; }
    // PrintObject by its ObjectID, to be used to uniquely bind slicing warnings to their source PrintObjects
    // in the notification center.
    const PrintObject*          get_object(ObjectID object_id) const {
        auto it = std::find_if(m_objects.begin(), m_objects.end(),
            [object_id](const PrintObject *obj) { return obj->id() == object_id; });
        return (it == m_objects.end()) ? nullptr : *it;
    }
    //BBS: Function to get m_brimMap;
    std::map<ObjectID, ExtrusionEntityCollection>&
        get_brimMap() { return m_brimMap; }

    // How many of PrintObject::copies() over all print objects are there?
    // If zero, then the print is empty and the print shall not be executed.
    unsigned int                num_object_instances() const;

    // For Perl bindings.
    PrintObjectPtrs&            objects_mutable() { return m_objects; }
    PrintRegionPtrs&            print_regions_mutable() { return m_print_regions; }
    std::vector<size_t>         layers_sorted_for_object(float start, float end, std::vector<LayerPtrs> &layers_of_objects, std::vector<BoundingBox> &boundingBox_for_objects, std::vector<Points>& objects_instances_shift);

    struct SkirtBrimGroup {
        ExtrusionEntityCollection     skirt;
        std::vector<ObjectInstanceID> instances;
    };

    const ExtrusionEntityCollection& skirt() const { return m_skirt; }
    const std::vector<SkirtBrimGroup>& skirt_brim_groups() const { return m_skirt_brim_groups; }
    const std::map<ObjectInstanceID, ExtrusionEntityCollection>& brim_map_by_instance() const { return m_brimMapByInstance; }
    const std::map<ObjectInstanceID, ExtrusionEntityCollection>& support_brim_map_by_instance() const { return m_supportBrimMapByInstance; }
    bool has_shared_per_object_skirt() const { return m_has_shared_per_object_skirt; }
    // Convex hull of the 1st layer extrusions, for bed leveling and placing the initial purge line.
    // It encompasses the object extrusions, support extrusions, skirt, brim, wipe tower.
    // It does NOT encompass user extrusions generated by custom G-code,
    // therefore it does NOT encompass the initial purge line.
    // It does NOT encompass MMU/MMU2 starting (wipe) areas.
    const Polygon&                   first_layer_convex_hull() const { return m_first_layer_convex_hull; }

    const PrintStatistics&      print_statistics() const { return m_print_statistics; }
    PrintStatistics&            print_statistics() { return m_print_statistics; }

    // Wipe tower support.
    bool                        has_wipe_tower() const;
    // 1-based physical filament for the Creality tower; 0 keeps automatic selection.
    int                         creality_wipe_tower_filament() const;
    // Estimate from an explicit configuration without changing the slicing cache.
    static WipeTowerPreview      estimate_wipe_tower_preview(const PrintConfig& config, size_t filaments_cnt,
                                                            double layer_height, double height,
                                                            const std::vector<unsigned int>& physical_filament_ids = {});
    std::shared_ptr<const WipeTowerPreview> sliced_execution_tower_preview() const;
    std::shared_ptr<const WipeTowerPreview> outside_bed_tower_preview() const;
    // Bed validation may reuse a failed or moved tower without making its G-code current.
    std::shared_ptr<const WipeTowerPreview> measured_tower_preview() const;
    const WipeTowerData&        wipe_tower_data(size_t filaments_cnt = 0) const;
    const ToolOrdering& 		tool_ordering() const { return m_tool_ordering; }

    bool                        enable_timelapse_print() const;
    // Smooth timelapse may use a camera tower while material changes still
    // use the no-prime-tower fill flush path.
    bool                        needs_timelapse_tower() const;

	std::string                 output_filename(const std::string &filename_base = std::string()) const override;

	std::string                 get_model_name() const;
	std::string                 get_plate_number_formatted() const;

    size_t                      num_print_regions() const throw() { return m_print_regions.size(); }
    const PrintRegion&          get_print_region(size_t idx) const  { return *m_print_regions[idx]; }
    const ToolOrdering&         get_tool_ordering() const { return m_wipe_tower_data.tool_ordering; }
    const float*                lockedzag_skin_infill_depth(const LayerRegion& layer_region) const;
    const float*                lockedzag_skin_infill_depth(const LayerRegion& layer_region, const Surface& surface) const;
    const float*                layer_filament_wipe_packing_sparse_infill_density(const LayerRegion& layer_region, const Surface& surface) const;
    const std::vector<FlushReceiver::EventDensityTarget>& flush_receiver_density_targets() const
    { return m_flush_receiver_density_targets; }
    bool                        layer_filament_wipe_packing_force_plain_infill(const LayerRegion& layer_region, const Surface& surface) const;
    size_t                      no_tower_purge_extruder_count() const;
    bool                        should_collect_support_receiver_metadata() const;
    float                       no_tower_thermal_purge_volume(coordf_t print_z, unsigned int old_extruder, unsigned int new_extruder) const;
    bool                        layer_filament_wipe_packing_uses_infill(coordf_t print_z, unsigned int old_extruder, unsigned int new_extruder) const;
    const FillTower::LayerFilamentWipePackingTransitionRegionVolumes* layer_filament_wipe_packing_transition_region_volumes(coordf_t print_z, unsigned int old_extruder, unsigned int new_extruder) const;

    //BBS: plate's origin related functions
    void set_plate_origin(Vec3d origin) { m_origin = origin; }
    const Vec3d get_plate_origin() const { return m_origin; }
    //BBS: export gcode from previous gcode file from 3mf
    void set_gcode_file_ready();
    void set_gcode_file_invalidated();
    // One-shot runtime request. The machine configuration only enables the
    // feature; accepting Fix arms exactly the next G-code export for the full
    // protection pass without persisting that decision in project/plate data.
    void request_pathological_protection()
    {
        m_pathological_protection_requested.store(true, std::memory_order_release);
    }
    bool consume_pathological_protection_request()
    {
        return m_pathological_protection_requested.exchange(false, std::memory_order_acq_rel);
    }
    void clear_pathological_protection_request()
    {
        m_pathological_protection_requested.store(false, std::memory_order_release);
    }
    void export_gcode_from_previous_file(const std::string& file, GCodeProcessorResult* result, ThumbnailsGeneratorCallback thumbnail_cb = nullptr);
    //BBS: add modify_count logic
    int get_modified_count() const {return m_modified_count;}
    //BBS: add status for whether support used
    bool is_support_used() const {return m_support_used;}
    std::string get_conflict_string() const
    {
        std::string result;
        if (m_conflict_result) {
            result = "Found gcode path conflicts between object " + m_conflict_result.value()._objName1 + " and " + m_conflict_result.value()._objName2;
        }

        return result;
    }

    //BBS
    static StringObjectException sequential_print_clearance_valid(const Print &print, Polygons *polygons = nullptr, std::vector<std::pair<Polygon, float>>* height_polygons = nullptr);
    ConflictResultOpt            get_conflict_result() const { return m_conflict_result; }

    // Return 4 wipe tower corners in the world coordinates (shifted and rotated), including the wipe tower brim.
    std::vector<Point>  first_layer_wipe_tower_corners(bool check_wipe_tower_existance=true) const;

    //SoftFever
    void set_is_BBL_printer(bool isBBLPrinter);
    const bool is_BBL_printer() const;

    void set_is_CX_printer(bool isCXPrinter){ m_isCXPrinter = isCXPrinter; }
    const bool is_CX_printer() const{ return m_isCXPrinter; }

    CalibMode& calib_mode() { return m_calib_params.mode; }
    const CalibMode calib_mode() const { return m_calib_params.mode; }
    void set_calib_params(const Calib_Params& params);
    const Calib_Params& calib_params() const { return m_calib_params; }
    Vec2d translate_to_print_space(const Vec2d &point) const;
    // scaled point
    Vec2d translate_to_print_space(const Point &point) const;

    //move around wipe tower
    float        get_wipe_tower_depth() const { return m_wipe_tower_data.depth; }
    BoundingBoxf get_wipe_tower_bbx() const { return m_wipe_tower_data.bbx; }

    void setMultiColor(bool multiColor) { m_isMultiColor = multiColor; }
    bool getMultiColor() const { return m_isMultiColor; }
    void setCrealityOS(bool isCrealityOS) { m_isCrealityOS = isCrealityOS; }
    bool getCrealityOS() const { return m_isCrealityOS; }
    void setCrealityCFS(bool isCrealityCFS) { m_isCrealityCFS = isCrealityCFS; }
    bool getCrealityCFS() const { return m_isCrealityCFS; }

    bool is_all_objects_are_short() const {
        return std::all_of(this->objects().begin(), this->objects().end(), [&](PrintObject* obj) { return obj->height() < scale_(this->config().nozzle_height.value); });
    }
    // Orca: Implement prusa's filament shrink compensation approach
    // Returns if all used filaments have same shrinkage compensations.
     bool has_same_shrinkage_compensations() const;
    // Returns scaling for each axis representing shrinkage compensations in each axis.
     Vec3d shrinkage_compensation() const;
    // Explicit, validated 0-based physical filament IDs; does not inspect
    // PrintObjects or region caches during an incoming namespace transition.
    Vec3d shrinkage_compensation(const std::vector<unsigned int> &physical_filament_ids_0based) const;

    std::tuple<float, float> object_skirt_offset(double margin_height = 0) const;

    bool has_critical_warning_status() const { 
        return has_critical_warnings();
    }

    void set_print_uuid(const std::string& print_uuid) { m_print_uuid = print_uuid;}
    std::string get_print_uuid() const { return m_print_uuid; }

    void        set_creality_task_id(const std::string& task_id) { m_creality_task_id = task_id; }
    std::string get_creality_task_id() const { return m_creality_task_id; }

protected:
    // Invalidates the step, and its depending steps in Print.
    bool                invalidate_step(PrintStep step);

private:
    //BBS
    StringObjectException validate_impl(StringObjectException* warning, Polygons* collison_polygons,
        std::vector<std::pair<Polygon, float>>* height_polygons, bool before_filament_mapping,
        const WipeTowerPreviewLookup& lookup, bool& tower_pending, WipeTowerBedCheck& tower_check) const;
    static StringObjectException check_multi_filament_valid(const Print &print);

    // Model, support and optional custom tools; never queries wipe tower state.
    std::vector<unsigned int> extruders_without_wipe_tower(bool conside_custom_gcode) const;

    // Actual Texture path overrides plus active non-Texture tools. Only call
    // from stable planning phases, with no worker modifying extrusion paths.
    std::set<unsigned int> actual_path_physical_extruders() const;

    bool                invalidate_state_by_config_options(const ConfigOptionResolver &new_config, const std::vector<t_config_option_key> &opt_keys);
    struct FilamentMappingState {
        std::vector<int> print_map;
        std::vector<int> print_map_2;
        std::vector<int> print_volume_map;
        std::vector<int> full_map;
        std::vector<int> full_map_2;
        std::vector<int> full_volume_map;
        FilamentMapMode  full_map_mode;
        DynamicPrintConfig retraction_config;
        bool layering_changed {false};
    };
    // Per Print/task snapshot. Keys use the real map, never its runtime mixed proxies.
    struct FilamentCompatibilityCache {
        bool valid {false};
        int modified_count {-1};
        int plate_index {-1};
        size_t model_id {0};
        DynamicPrintConfig inputs;
        std::vector<int> physical_map;
        // Effective real components and invalid references for each virtual slot.
        std::vector<std::pair<std::vector<unsigned int>, std::vector<unsigned int>>> mixed_usage;
        std::vector<std::optional<ParsedFilamentRule>> rules;
        std::vector<std::optional<FilamentCompatibilityResult>> checked;
        bool final_usage_checked {false};
        bool notification_sent {false};
        std::string published_warning;
    };
    FilamentCompatibilityCache m_filament_compatibility_cache;
    std::vector<unsigned int> collect_filament_compatibility_usage(bool final_paths) const;
    void ensure_filament_nozzle_compatibility(const std::vector<int> &physical_map, bool final_paths);
    void ensure_final_filament_nozzle_compatibility();
    void publish_filament_compatibility_warnings();

    FilamentMappingState resolve_filament_mapping(bool before_slicing = false);
    // Object -> 1-based physical filament and nozzle. Zero marks an invalid assignment.
    using SequentialTools = std::map<ObjectID, std::pair<unsigned int, unsigned int>>;
    SequentialTools resolve_sequential_tools() const;
    double resolve_single_diameter_layering_nozzle(std::string *reason = nullptr) const;
    bool   resolved_prime_tower_enabled(bool native_route_only = false) const;
    bool   resolved_independent_support_layer_height() const;
    void                 restore_filament_mapping(FilamentMappingState state);
    DynamicPrintConfig  materialize_filament_retraction_config(
        const DynamicPrintConfig &full_config, const std::vector<int> &effective_filament_map,
        size_t logical_filament_count) const;

    using ContactSchedules = std::vector<std::pair<PrintObject *, PreparedLayerSchedule>>;
    bool                prepare_model_contact_schedules(const MultiDiameter::ObjectPathConflict *conflict,
                                                        std::function<bool()> *retry_at_lower_cap = nullptr,
                                                        ContactSchedules *deferred = nullptr);
    bool                install_model_contact_schedules(ContactSchedules replacements);
    void                _make_skirt();
    void                _make_wipe_tower(bool single_color_flush = false);
    ScopeGuard          cache_no_tower_purge_mode();
    using NoTowerPurgePlan = std::map<FillTower::LayerFilamentWipePackingTransition, float>;
    // True only if this correction preserved the prepared perimeter geometry.
    bool process_with_layer_schedules(long long* time_cost_with_cache, bool use_cache, bool contact_retry,
                                      FillTower::IdlePurgeDensityCache* density_cache = nullptr, const NoTowerPurgePlan* previous = nullptr);
    void process_geometry(long long* time_cost_with_cache, bool use_cache, bool requested_cached_input,
                          bool planned_execution, bool contact_retry, FillTower::IdlePurgeDensityCache* density_cache);
    bool replan_idle_purge_layers(const NoTowerPurgePlan& previous, FillTower::IdlePurgeDensityCache& density_cache);
    std::map<PrintObject*, LayerPtrs> retire_unused_receiver_skins(const std::set<double>* heights = nullptr);
    std::optional<NoTowerPurgePlan> revised_no_tower_idle_purge_plan(const GCode& gcode) const;
    bool needs_no_tower_idle_timing() const;
    bool can_refresh_external_purge_budgets() const;
    void refresh_external_purge_budgets(NoTowerPurgePlan revised);
    void                clear_lockedzag_skin_infill_depths();
    bool                update_lockedzag_skin_infill_depths_from_actual(const ToolOrdering& tool_ordering, bool perform_density_search = true);
    void                rebuild_lockedzag_infill_after_skin_replan();
    void                finalize_first_layer_convex_hull();

    // Islands of objects and their supports extruded at the 1st layer.
    Polygons            first_layer_islands() const;

    // Runtime plate route: zero keeps the fine grid, positive slices directly at this diameter.
    double                                  m_single_diameter_layering_nozzle {0.};
    SequentialTools                         m_sequential_tools;
    PrintConfig                             m_config;
    PrintObjectConfig                       m_default_object_config;
    PrintRegionConfig                       m_default_region_config;
    // Version-0 local vectors still use global source-row indices. Shared local
    // overrides instead match the selected identities in the runtime context.
    std::vector<int>                        m_process_variant_source_indices;
    DynamicPrintConfig                     m_process_variant_context;
    MixedFilamentManager                    m_mixed_filament_mgr;
    TextureMappingManager                   m_texture_mapping_mgr;
    PrintObjectPtrs                         m_objects;
    PrintRegionPtrs                         m_print_regions;
    
    bool m_isMultiColor {false};
    bool m_isCrealityOS {false};
    bool m_isCrealityCFS {false};
    bool m_isCXPrinter {false};

    // Ordered collections of extrusion paths to build skirt loops and brim.
    ExtrusionEntityCollection               m_skirt;
    std::vector<SkirtBrimGroup>              m_skirt_brim_groups;
    bool                                     m_has_shared_per_object_skirt { false };
    // BBS: collecting extrusion paths to build brim by objs
    std::map<ObjectID, ExtrusionEntityCollection>         m_brimMap;
    std::map<ObjectID, ExtrusionEntityCollection>         m_supportBrimMap;
    // Orca migration: legacy object maps remain compatibility outputs while
    // instance views own transitional G-code scheduling and skirt grouping.
    std::map<ObjectInstanceID, ExtrusionEntityCollection> m_brimMapByInstance;
    // Temporary role-preserving view until Support Brim joins Orca's group owner.
    std::map<ObjectInstanceID, ExtrusionEntityCollection> m_supportBrimMapByInstance;
    std::map<ObjectInstanceID, ExPolygons>                 m_objectBrimAreasByInstance;
    // Convex hull of the 1st layer extrusions.
    // It encompasses the object extrusions, support extrusions, skirt, brim, wipe tower.
    // It does NOT encompass user extrusions generated by custom G-code,
    // therefore it does NOT encompass the initial purge line.
    // It does NOT encompass MMU/MMU2 starting (wipe) areas.
    Polygon                                 m_first_layer_convex_hull;
    Points                                  m_skirt_convex_hull;

    // Following section will be consumed by the GCodeGenerator.
    ToolOrdering 							m_tool_ordering;
    WipeTowerData                           m_wipe_tower_data {m_tool_ordering};
    std::shared_ptr<MultiDiameter::ModelGeometryCache> m_model_geometry_cache;
    // Published with a completed mixed-diameter export, guarded by state_mutex().
    std::shared_ptr<const WipeTowerPreview>  m_execution_tower_preview;
    // Retain only a completed export across pose-only edits, never a running job's preview.
    std::shared_ptr<const WipeTowerPreview>  m_moved_tower_preview;
    mutable std::shared_ptr<const WipeTowerPreview> m_outside_bed_tower_preview;
    void set_outside_bed_tower_preview(std::shared_ptr<const WipeTowerPreview> preview) const;
    StringObjectException validate_tower_on_plate(const Polygon& footprint) const;
    void update_execution_tower_preview(const MultiDiameter::PreparedExecutionInput* input);
    std::function<void(const std::vector<float>&, std::function<void()>*)> m_regenerate_idle_purge_tower;
    std::vector<float> m_normal_tower_purge_volumes; // In the same order as the idle purge events.
    NoTowerPurgePlan m_no_tower_thermal_purge_volumes;
    std::atomic<int> m_cached_no_tower_extruder_count{-1};
    std::atomic<int> m_cached_support_receiver_collection{-1};
    std::map<const LayerRegion*, float>     m_lockedzag_skin_infill_depths;
    std::map<const Surface*, float>         m_lockedzag_surface_skin_infill_depths;
    std::map<const Surface*, float>         m_layer_filament_wipe_packing_sparse_infill_densities;
    // Value identities survive model-only fill rebuilding. Never store trial
    // source pointers here; final path reservations live only in ToolOrdering.
    std::vector<FlushReceiver::EventDensityTarget> m_flush_receiver_density_targets;
    std::set<const Surface*>                m_layer_filament_wipe_packing_plain_infill_surfaces;
    std::set<FillTower::LayerFilamentWipePackingTransition> m_layer_filament_wipe_packing_blocked_transitions;
    std::set<FillTower::LayerFilamentWipePackingTransition> m_layer_filament_wipe_packing_infill_transitions;
    std::map<FillTower::LayerFilamentWipePackingTransition, FillTower::LayerFilamentWipePackingTransitionRegionVolumes> m_layer_filament_wipe_packing_transition_region_volumes;

    // Estimated print time, filament consumed.
    PrintStatistics                         m_print_statistics;
    // Runtime artifact identity: direct ordinary export must not reuse a file
    // generated by a prepared plan. GUI Save may copy either completed artifact.
    bool                                    m_gcode_export_uses_execution_plan {false};
    bool                                    m_support_used {false};

    //BBS: plate's origin
    Vec3d   m_origin {0, 0, 0};
    //BBS: modified_count
    int     m_modified_count {0};
    //BBS
    ConflictResultOpt m_conflict_result;
    FakeWipeTower     m_fake_wipe_tower;
    
    //Creality:
    ToolpathOutsideResultOpt m_toolpath_outside_result;

    //SoftFever: calibration
    Calib_Params m_calib_params;

    std::string m_print_uuid;
    // Accessed by the export owner under the existing Print worker lifecycle.
    std::shared_ptr<GCodeExportWriteTask> m_gcode_write_task;

    std::string m_creality_task_id;

    // Runtime-only; never serialized into a preset, project, or plate config.
    std::atomic_bool m_pathological_protection_requested {false};

    // To allow GCode to set the Print's GCodeExport step status.
    friend class GCode;
    // Allow PrintObject to access m_mutex and m_cancel_callback.
    friend class PrintObject;

public:
    //BBS: this was a print config and now seems to be useless so we move it to here
    // ORCA: parameter below is now back to being a user option (min_skirt_length)
    //static float min_skirt_length;

    std::unique_ptr<creality::MachineVender> m_machine_vender;
	
#ifdef BENCH_DEBUG
    Debugger* debugger = nullptr;
#endif
};

} /* slic3r_Print_hpp_ */

#endif
