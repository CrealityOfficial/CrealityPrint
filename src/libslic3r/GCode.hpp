#ifndef slic3r_GCode_hpp_
#define slic3r_GCode_hpp_

#include "libslic3r.h"
#include "ExPolygon.hpp"
#include "AABBTreeIndirect.hpp"
#include "SupportRiskAnalysis.hpp"
#include "GCodeWriter.hpp"
#include "Layer.hpp"
#include "ZAA.hpp"
#include "Point.hpp"
#include "PlaceholderParser.hpp"
#include "Print.hpp"
#include "PrintConfig.hpp"
#include "GCode/AvoidCrossingPerimeters.hpp"
#include "GCode/CoolingBuffer.hpp"
#include "GCode/CustomFanControl.hpp"
#include "GCode/FanMover.hpp"
#include "GCode/RetractWhenCrossingPerimeters.hpp"
#include "GCode/SpiralVase.hpp"
#include "GCode/ToolOrdering.hpp"
#include "GCode/WipeTower.hpp"
#include "GCode/PrintExecutionPlan.hpp"
#include "GCode/SeamPlacer.hpp"
#include "GCode/GCodeProcessor.hpp"
#include "GCode/GCodeExportBuffer.hpp"
#include "EdgeGrid.hpp"
#include "GCode/ThumbnailData.hpp"
#include "libslic3r/ObjectID.hpp"
#include "GCode/ExtrusionProcessor.hpp"
#include "FDM/NoWipeTowerPrintStart.hpp"
#include "FDM/TimeFlushChannelTimer.hpp"
#include "FDM/NoWipeTowerMaterialChange.hpp"
#include "FDM/WipeTowerIdlePurge.hpp"
#include "Fill/Tower/FillLayerFilamentWipePacking.hpp"

#include "GCode/PressureEqualizer.hpp"
#include "GCode/SmoothSpeedAndAcc.hpp"
#include "GCode/SmallAreaInfillFlowCompensator.hpp"
#include "GCode/InfillStartSpeed.hpp"

#include <memory>
#include <optional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <cfloat>
#include <functional>
#include <tuple>
#include <unordered_set>
#include <unordered_map>

namespace Slic3r {

// Forward declarations.
class GCode;
class IdlePurgeReplay;
class TimeFlushToolchanges;
class WipeTowerTiming;
struct TimeFlushToolchange;
class Print;
class PrintObject;
class PrintRegion;
class TextureMappingCandidateSetCache;
class TextureMappingLineWidthWeightField;
class TextureMappingSurfaceSamplerCache;

namespace FlushReceiver {
class ExportSession;
class LayerPlan;
struct ReceiverReservation;
struct TransitionPlan;
}
namespace MultiDiameter { struct PreparedExecutionInput; }

namespace { struct Item; }
struct PrintInstance;
class ConstPrintObjectPtrsAdaptor;

class OozePrevention {
public:
    bool enable;
    Points standby_points;

    OozePrevention() : enable(false) {}
    std::string pre_toolchange(GCode &gcodegen);
    std::string post_toolchange(GCode &gcodegen);
    int print_temperature(const GCode& gcodegen) const;
};

enum class SolidSkeletonLayerTaskMode {
    Normal,
    SkeletonOnly,
    SkipSkeleton,
    NoWipeBootstrapShellThenFlush,
    NoWipeTopShellOnlyDeferInfill,
    NoWipeTopDeferredInfillOnly
};

class Wipe {
public:
    bool enable;
    Polyline path;
    struct RetractionValues{
        double retractLengthBeforeWipe;
        double retractLengthDuringWipe;
    };

    Wipe() : enable(false) {}
    bool has_path() const { return !this->path.points.empty(); }
    void reset_path() { this->path = Polyline(); }
    std::string wipe(GCode &gcodegen, double length, bool toolchange = false, bool is_last = false);
    RetractionValues calculateWipeRetractionLengths(GCode& gcodegen, bool toolchange);
};

class WipeTowerIntegration {
public:
    WipeTowerIntegration(
        Print*                                                      print,                                            
        const PrintConfig                                           &print_config,
        // BBS: add partplate logic
        const int                                                    plate_idx,
        const Vec3d                                                  plate_origin,
        const std::vector<WipeTower::ToolChangeResult>              &priming,
        const std::vector<std::vector<WipeTower::ToolChangeResult>> &tool_changes,
        const WipeTower::ToolChangeResult                           &final_purge,
        bool                                                          timelapse_tower_only = false,
        bool                                                          time_flush_tower = false) :
        m_left(/*float(print_config.wipe_tower_x.value)*/ 0.f),
        m_right(float(/*print_config.wipe_tower_x.value +*/ print_config.prime_tower_width.value)),
        m_wipe_tower_pos(float(print_config.wipe_tower_x.get_at(plate_idx)), float(print_config.wipe_tower_y.get_at(plate_idx))),
        m_wipe_tower_rotation(float(print_config.wipe_tower_rotation_angle)),
        m_extruder_offsets(print_config.extruder_offset.values),
        m_priming(priming),
        m_tool_changes(tool_changes),
        m_final_purge(final_purge),
        m_timelapse_tower_only(timelapse_tower_only),
        m_time_flush_tower(time_flush_tower),
        m_layer_idx(-1),
        m_tool_change_idx(0),
        m_plate_origin(plate_origin),
        m_single_extruder_multi_material(print_config.single_extruder_multi_material),
        m_extruder_is_offset(print_config.filament_can_change),
        m_enable_timelapse_print(print_config.timelapse_type.value == TimelapseType::tlSmooth),
        m_is_first_print(true),
        m_isCrealityCFS(false),
        m_print(print)
    {}

    std::string prime(GCode &gcodegen);
    void next_layer() { ++ m_layer_idx; m_tool_change_idx = 0; }
    void begin_tower_layer(const LayerTools& source);
    void check_shared_range_complete() const;
    std::string tool_change(GCode &gcodegen, int extruder_id, bool finish_layer);
    std::string active_tool_tower_layer(GCode &gcodegen);
    bool is_empty_wipe_tower_gcode(GCode &gcodegen, int extruder_id, bool finish_layer);
    std::string finalize(GCode &gcodegen);
    std::vector<float> used_filament_length() const;

    // Current tower surface and the outgoing visit's purge share a coordinate frame; both must already be printed.
    static std::string wipe_nozzle_on_printed_tower(GCode& gcodegen, const Print& print,
        const std::vector<const WipeTower::ToolChangeResult*>& printed, const WipeTower::ToolChangeResult* outgoing_purge, double tower_z,
        const Vec2f& purge_entry, double model_z, const Vec2f& world_origin, float rotation_degrees, const Point& next_target,
        double minimum_exit_z = 0.);
    static std::optional<Polyline> tower_wipe_extension(GCode& gcodegen, const Print& print,
        const WipeTower::ToolChangeResult& tcr, unsigned new_filament, const std::vector<Vec2f>& wipe_path, double tower_z,
        const Vec2f& world_origin, float rotation_degrees);

    bool is_first_print() const { return m_is_first_print;}
    void set_is_first_print(bool is) { m_is_first_print = is; }

    bool is_creality_cfs() const { return m_isCrealityCFS; }
    void set_creality_cfs(bool cfs) { m_isCrealityCFS = cfs; }

    bool enable_timelapse_print() const { return m_enable_timelapse_print; }
    bool timelapse_tower() const { return m_timelapse_tower_only; }
    bool time_flush_tower() const { return m_time_flush_tower; }
    bool tower_only() const { return timelapse_tower() || time_flush_tower(); }
    void set_wipe_tower_depth(float depth) { m_wipe_tower_depth = depth; }
    void set_wipe_tower_bbx(const BoundingBoxf& bbx) { m_wipe_tower_bbx = bbx; }

private:
    WipeTowerIntegration& operator=(const WipeTowerIntegration&);
    bool shared_record_due(const GCode& gcodegen, int extruder_id, bool finish_layer) const;
    std::optional<SharedWipeTowerRange> m_shared_range;
    std::string append_tcr_creality(GCode &gcodegen, const WipeTower::ToolChangeResult &tcr, int new_extruder_id, double z = -1.);
    std::string append_tcr_creality_cfs(GCode& gcodegen, const WipeTower::ToolChangeResult& tcr, int new_extruder_id, double z = -1.) const;
    std::string append_tcr(GCode &gcodegen, const WipeTower::ToolChangeResult &tcr, int new_extruder_id, double z = -1.) const;
    std::string append_tcr2(GCode &gcodegen, const WipeTower::ToolChangeResult &tcr, int new_extruder_id, double z = -1.) const;

    Polyline generate_path_to_wipe_tower(const Point&       start_pos,
                                         const Point&       end_pos,
                                         const Polygon&     avoid_polygon,
                                         const BoundingBox& printer_bbx) const;

    std::string post_process_wipe_tower_moves_wipe_head(const WipeTower::ToolChangeResult& tcr,
                                                        const Vec2f&                       translation,
                                                        std::optional<Vec2d>&              in_tower_entry,
                                                        std::string&                       wipe_head_path,
                                                        int&                               wipe_block_type,
                                                        float                              angle,
                                                        double                             wipe_tower_z) const;

    // Postprocesses gcode: rotates and moves G1 extrusions and returns result
    std::string post_process_wipe_tower_moves(const WipeTower::ToolChangeResult& tcr,
                                              const Vec2f&                       translation,
                                              float                              angle, float z = .0f, bool change_m = false) const;
    // Postprocesses gcode: rotates and moves G1 extrusions and returns result

    std::string post_process_wipe_tower_moves_wipe(const WipeTower::ToolChangeResult& tcr,
                                              const Vec2f&                       translation,
                                              float                              angle,
                                              float                              z = .0f,
                                              bool change_m = false) const;
    // Left / right edges of the wipe tower, for the planning of wipe moves.
    const float                                                  m_left;
    const float                                                  m_right;
    const Vec2f                                                  m_wipe_tower_pos;
    const float                                                  m_wipe_tower_rotation;
    const std::vector<Vec2d>                                     m_extruder_offsets;

    // Reference to cached values at the Printer class.
    const std::vector<WipeTower::ToolChangeResult>              &m_priming;
    const std::vector<std::vector<WipeTower::ToolChangeResult>> &m_tool_changes;
    const WipeTower::ToolChangeResult                           &m_final_purge;
    // Current layer index.
    int                                                          m_layer_idx;
    int                                                          m_tool_change_idx;
    double                                                       m_last_wipe_tower_print_z = 0.f;
    double                                                       m_printed_tower_z = 0.;
    double                                                       m_tower_exit_used_filament = 0.;
    int                                                          m_tower_exit_filament = -1;
    std::vector<const WipeTower::ToolChangeResult*>               m_printed_tower_results;

    // BBS
    Vec3d                                                        m_plate_origin;
    bool                                                         m_single_extruder_multi_material;
    bool                                                         m_extruder_is_offset;
    bool                                                         m_enable_timelapse_print;
    bool                                                         m_timelapse_tower_only;
    bool                                                         m_time_flush_tower;
    bool                                                         m_is_first_print;
    bool                                                         m_isCrealityCFS;

    Print*                                                       m_print;
    BoundingBoxf                                                 m_wipe_tower_bbx;
    float                                                        m_wipe_tower_depth;
    unsigned int                                                 m_purge_toolchange_count = 0;
    const WipeTower::ToolChangeResult*                           m_current_visit_purge = nullptr;
};

class ColorPrintColors
{
    static const std::vector<std::string> Colors;
public:
    static const std::vector<std::string>& get() { return Colors; }
};

struct LayerResult {
    std::string gcode;
    size_t      layer_id;
    // Is spiral vase post processing enabled for this layer?
    bool        spiral_vase_enable { false };
    // Should the cooling buffer content be flushed at the end of this layer?
    bool        cooling_buffer_flush { false };
    // the layer store pos of gcode
    size_t      gcode_store_pos = 0;
    // store each layer_time
    float       layer_time = 0;
    // Is indicating if this LayerResult should be processed, or it is just inserted artificial LayerResult.
    // It is used for the pressure equalizer because it needs to buffer one layer back.
    bool        nop_layer_result { false };
    // Captured by parsing and carried with this layer across pipeline stages.
    // The writer must not read the parser's concurrently changing position.
    float       cooling_layer_end_z { 0.f };

    static LayerResult make_nop_layer_result() { return {"", std::numeric_limits<coord_t>::max(), false, false, 0, 0, true}; }
};

// One ordered export write. Header and tail leave has_layer false.
struct ExportChunk {
    std::string gcode;
    bool        has_layer { false };
    size_t      layer_id { 0 };
    size_t move_capacity_hint { 0 }; // Existing cooling records; not an exact output count.
};

struct FlushConfig
{
    int box_first_clean_length;
    int box_need_clean_length;
    int box_need_clean_length_max;
} ;
void cal_flush_list(float src_length, std::vector<float>& cal_length, const FlushConfig& cfg);
class GCode {
    friend class IdlePurgeReplay;
    friend struct IdlePurgeCheckpoint;
    IdlePurgeReplay* m_idle_replay = nullptr;

public:
    GCode();
    ~GCode();

    // throws std::runtime_exception on error,
    // throws CanceledException through print->throw_if_canceled().
    // A candidate is published only after its timing is verified. False means no file was published.
    bool            do_export(Print* print, const char* path, GCodeProcessorResult* result = nullptr,
                              ThumbnailsGeneratorCallback thumbnail_cb = nullptr, PlateObjectBitmapGeneratorCallback plate_object_bitmap_cb = nullptr,
                              const MultiDiameter::PreparedExecutionInput* execution_input = nullptr,
                              const std::function<bool(const std::vector<float>&)>& accept_tower_plan = {}, WipeTowerTiming* timing = nullptr);

    void analyze_idle_purges(Print* print, const char* path, WipeTowerTiming* timing = nullptr) {
        m_idle_purge_analysis = true;
        try { do_export(print, path, nullptr, {}, {}, nullptr, {}, timing); }
        catch (...) { m_idle_purge_analysis = false; throw; }
        m_idle_purge_analysis = false;
    }
    const std::vector<float>& idle_purge_events() const { return m_idle_purge_events; }
    using NoTowerIdlePurgeEvents = std::vector<std::pair<FillTower::LayerFilamentWipePackingTransition, float>>;
    const NoTowerIdlePurgeEvents& no_tower_idle_purge_events() const { return m_no_tower_idle_purge_events; }

    //BBS: set offset for gcode writer
    void set_gcode_offset(double x, double y) { m_writer.set_xy_offset(x, y); m_processor.set_xy_offset(x, y);}

    // Exported for the helper classes (OozePrevention, Wipe) and for the Perl binding for unit tests.
    const Vec2d&    origin() const { return m_origin; }
    void                     set_origin(const Vec2d& pointf, const Transform3d& trafo = Transform3d());
    void            set_origin(const coordf_t x, const coordf_t y) { this->set_origin(Vec2d(x, y)); }
    bool                     get_belt() const { return m_belt; };
    void                     set_belt(bool _belt) { m_belt = _belt; }
    const Point&    last_pos() const { return m_last_pos; }
    Vec2d           point_to_gcode(const Point &point) const;
    Vec2d           point_to_gcode(const Point &point, unsigned int extruder_id) const;
    Point           gcode_to_point(const Vec2d &point) const;
    Vec2d point_to_gcode_quantized(const Point& point) const;
    const FullPrintConfig &config() const { return m_config; }
    const Layer*    layer() const { return m_layer; }
    GCodeWriter&    writer() { return m_writer; }
    const GCodeWriter& writer() const { return m_writer; }
    PlaceholderParser& placeholder_parser() { return m_placeholder_parser_integration.parser; }
    const PlaceholderParser& placeholder_parser() const { return m_placeholder_parser_integration.parser; }
    // Process a template through the placeholder parser, collect error messages to be reported
    // inside the generated string and after the G-code export finishes.
    std::string     placeholder_parser_process(const std::string &name, const std::string &templ, unsigned int current_extruder_id, const DynamicConfig *config_override = nullptr);
    bool            enable_cooling_markers() const { return m_enable_cooling_markers; }
    std::string     extrusion_role_to_string_for_parser(const ExtrusionRole &);

    // For Perl bindings, to be used exclusively by unit tests.
    unsigned int    layer_count() const { return m_layer_count; }
    void            set_layer_count(unsigned int value) { m_layer_count = value; }
    void            apply_print_config(const PrintConfig &print_config);

    std::string     travel_to(const Point& point, ExtrusionRole role, std::string comment, double z = DBL_MAX,
                              bool exact_target_z = false, bool preserve_retraction = false);
    bool            needs_retraction(const Polyline& travel, ExtrusionRole role, LiftType& lift_type,
                                     std::optional<bool>* inside_internal_regions = nullptr);
    std::string     retract(bool toolchange = false, bool is_last_retraction = false, LiftType lift_type = LiftType::NormalLift,
                            const Polyline* tower_wipe_path = nullptr, bool* tower_tail_wiped = nullptr);
    std::string     unretract(const double limitSpeed = 0.0f);
    std::string     unretract(const double limitSpeed, ExtrusionRole role);
    // Z for moves that cross the bed when printing by object: above every finished object, or z if that is higher.
    double          z_above_finished_objects(double z) const;
    std::string     set_extruder(unsigned int extruder_id, double print_z, bool by_object = false, bool change_tool = true, bool run_change_filament_gcode = true,
                                 const Vec2f* tool_change_pos_on_plate = nullptr,
                                 const FlushReceiver::TransitionPlan* receiver_plan = nullptr);
    enum class TowerWipeState { None, TailWiped, Lifted };
    std::string  set_extruder_new(unsigned int extruder_id,
                                          double       print_z,
                                          float        trc_wipe_volume,
                                          float        wipe_pos_x,
                                          float        wipe_pos_y,
                                          float        max_wipe_x,
                                          float        max_wipe_y,
                                          const Vec2f& tool_change_pos_on_plate,
                                          bool         by_object   = false,
                                          bool         change_tool = true,
                                          const FilamentChangeTopology* filament_change_topology = nullptr,
                                          float        wipe_tower_tail_flush_length = 0.f,
                                          const std::vector<std::pair<Vec2f, Vec2f>>& outer_wall_wipe_segments = {},
                                          const WipeTower::ExecutionTransaction* execution_transaction = nullptr,
                                          TowerWipeState tower_wipe_state = TowerWipeState::None,
                                          std::optional<size_t> execution_event_index = std::nullopt,
                                          std::function<std::string(double)> wipe_before_toolchange = {},
                                          bool initializing_primed_filament = false);
#ifdef SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT
    void            set_toolchange_source_object(const PrintObject *print_object);
    void            set_toolchange_target_object(const PrintObject *print_object);
    float           effective_retraction_distance_when_cut(unsigned int fallback_extruder_id) const;
    ConfigOptionFloats effective_retraction_distances_when_cut(unsigned int fallback_extruder_id) const;
#endif // SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT


    std::string     start_skeleton_flush_toolchange(unsigned int new_extruder_id, double print_z, float skeleton_flush_volume);

    std::string     finish_pending_skeleton_flush_toolchange(unsigned int extruder_id, double print_z, bool by_object = false, bool change_tool = true);

    void            set_tower_pos(Vec2d _pos);
    bool is_BBL_Printer();
    bool            is_CX_printer();
    double getLimitSpeed();

    // SoftFever
    std::string set_object_info(Print* print);

    std::string get_gcode_uuid() { return m_gcode_uuid; }

    // append full config to the given string
    static void append_full_config(const Print& print, std::string& str,
                                   const std::vector<unsigned int>& rendered_extruders = {});

    // Serialize one readable property token per physical nozzle, in physical nozzle order.
    // Token format: <diameter in millimeters>-<nozzle volume type name>.
    static std::string serialize_physical_nozzle_properties(const DynamicPrintConfig& config);

    // Object and support extrusions of the same PrintObject at the same print_z.
    // public, so that it could be accessed by free helper functions from GCode.cpp
    struct LayerToPrint
    {
        LayerToPrint() : object_layer(nullptr), support_layer(nullptr), original_object(nullptr) {}
        const Layer* 		object_layer;
        const SupportLayer* support_layer;
        const PrintObject*  original_object; //BBS: used for shared object logic
        const Layer* 		layer()   const
        {
            if (object_layer != nullptr)
                return object_layer;

            if (support_layer != nullptr)
                return support_layer;

            return nullptr;
        }

        const PrintObject* 	object()   const
        {
            return (this->layer() != nullptr) ? this->layer()->object() : nullptr;
        }
        coordf_t            print_z() const
        {
            coordf_t sum_z = 0.;
            size_t count = 0;
            if (object_layer != nullptr) {
                sum_z += object_layer->print_z;
                count++;
            }

            if (support_layer != nullptr) {
                sum_z += support_layer->print_z;
                count++;
            }

            return sum_z / count;
        }
    };

private:
    struct IslandHit {
        unsigned char valid;
        size_t island_idx;
    };

    // Cache only geometric classification, never task-dependent tool/override assignments.
    // Emission may reverse source entities, so their identity and first point are checked
    // again on each task before a hit is reused. Unreadable points retain the old fallback.
    struct CachedIslandHits {
        std::vector<const ExtrusionEntity*> entities;
        std::vector<Point> points;
        std::vector<IslandHit> hits;
    };

    struct IslandSpatialIndex;
    struct LayerIslandCache {
        bool test_order_ready = false;
        bool spatial_index_ready = false;
        bool time_flush_geometry_ready = false;
        std::vector<bool> time_flush_wide_islands;
        std::shared_ptr<const IslandSpatialIndex> spatial_index;
        std::vector<size_t> slices_test_order;
        std::map<const ExtrusionEntityCollection*, CachedIslandHits> collection_hits;
    };

    // Owned by one process_layers invocation; a repeated source layer is erased after
    // its last scheduled task. No cache is allocated for a source layer used only once.
    using ProcessLayerIslandCache = std::map<const Layer*, LayerIslandCache>;

    static std::shared_ptr<const IslandSpatialIndex> build_island_spatial_index(
        const Layer& layer, const std::vector<size_t>& slices_test_order);
    static bool copy_island_point(const ExtrusionEntity* entity, Point& out);
    static void refresh_cached_island_hits(
        const Layer& layer,
        const std::vector<size_t>& slices_test_order,
        const ExtrusionEntitiesPtr& entities,
        CachedIslandHits& cache, const IslandSpatialIndex* spatial_index);
    static void classify_island_hits(
        const Layer& layer,
        const std::vector<size_t>& slices_test_order,
        const std::vector<Point>& points,
        const std::vector<size_t>& point_indices,
        std::vector<IslandHit>& hits, const IslandSpatialIndex* spatial_index);

    // Only Print can supply a plan it has just built and owns for this export.
    bool do_export_impl(Print* print, const char* path, GCodeProcessorResult* result,
                        ThumbnailsGeneratorCallback thumbnail_cb, PlateObjectBitmapGeneratorCallback plate_object_bitmap_cb,
                        const MultiDiameter::PreparedExecutionInput* execution_input,
                        const std::function<bool(const std::vector<float>&)>& accept_tower_plan, WipeTowerTiming* timing,
                        bool owns_validated_plan, ConflictResultOpt *preview_conflict = nullptr);

    class GCodeOutputStream {
    public:
        GCodeOutputStream(GCodeExportBuffer &buffer, GCodeProcessor &processor, WipeTowerTiming* timing, bool probe = false) :
            m_buffer(buffer), m_processor(processor), m_timing(timing), m_probe_single_color_flush(probe) {}
        bool periodic_flush_emitted() const { return m_periodic_flush_emitted; }
        ~GCodeOutputStream() { this->close(); }

        void close();

        // Append text to the ordered export buffer.
        void write(const std::string& what);
        void write_layer(const std::string& what, size_t layer_id);
        void write_layer(std::string&& what, size_t layer_id);
        void write_layer_with_noprocess(const std::string& what, size_t layer_id);
        void write_layer_with_noprocess(std::string&& what, size_t layer_id);
        void write(const char* what);
        void write_with_noprocess(const std::string& what);
        void process_gcode(const std::string& gcode);
        void write_layer_end_position();
        void configure_time_flush(const DynamicPrintConfig& config, double interval, const std::string& script,
                                  std::shared_ptr<TimeFlushToolchanges> toolchanges, bool four_channels);
        std::string process_and_build_time_flush(const std::string& gcode);
        void set_idle_purge_events(std::vector<float>* events, NoTowerIdlePurgeEvents* no_tower_events) {
            m_idle_purge_events = events;
            m_no_tower_idle_purge_events = no_tower_events;
        }
        bool collecting_idle_purge_events() const { return m_idle_purge_events != nullptr; }
        bool time_flush_enabled() const { return m_idle_purge_events || m_time_flush_toolchanges || m_time_flush_skip_tower_travel || m_time_flush_channels ||
            (m_time_flush_interval > 0.0 && !m_time_flush_script.empty()); }
        // Append text to the ordered export buffer.
        // Add a newline, if the string does not end with a newline already.
        // Used to export a custom G-code section processed by the PlaceholderParser.
        void writeln(const std::string& what);

        // Format and append text through the same ordered output path.
        void write_format(const char* format, ...);
        void write_md5(std::string src_gcode_file);
    private:
        GCodeExportBuffer &m_buffer;
        bool m_open = true;
        WipeTowerIdlePurgeClock m_idle_purge_clock;
        size_t m_pending_idle_purge = size_t(-1);
        float m_pending_idle_purge_minimum = 0.f;
        std::vector<float>* m_idle_purge_events = nullptr;
        NoTowerIdlePurgeEvents* m_no_tower_idle_purge_events = nullptr;
        bool m_pending_no_tower_idle_purge = false;
        GCodeProcessor &m_processor;
        void write_bytes(const char* data, size_t size);
        void record_tower_change(const std::string& line);
        void record_channel_purge(const std::string& line);
        WipeTowerTiming* m_timing;
        bool m_probe_single_color_flush;
        bool m_periodic_flush_emitted = false;
        const DynamicPrintConfig* m_time_flush_config = nullptr;
        std::string m_time_flush_script;
        double m_time_flush_interval = 0.0;
        double m_time_flush_baseline = -1.0;
        std::optional<TimeFlushChannelTimer> m_time_flush_channels;
        struct ChannelPurge {
            size_t first_move;
            const char* end_tag;
        };
        std::optional<ChannelPurge> m_channel_purge;
        double m_time_flush_feedrate = 0.0;
        CustomFanControlTracker m_time_flush_model_fan;
        bool m_time_flush_skip_tower_travel = false;
        DynamicConfig m_time_flush_layer_context;
        std::shared_ptr<TimeFlushToolchanges> m_time_flush_toolchanges;
    };
    bool m_idle_purge_analysis = false;
    bool m_probe_single_color_flush = false;
    bool m_track_no_tower_idle_changes = false;
    std::vector<float> m_idle_purge_events;
    NoTowerIdlePurgeEvents m_no_tower_idle_purge_events;
    // Only populated for an external-only timing candidate. Distinguish repeated
    // occurrences even though the idle clock takes the maximum per Z/tool pair.
    struct ExternalPurgeEvidence {
        double actual_mm3;
        float filament_area;
        FlushConfig grouping;
        std::vector<float> lengths;
        bool covers_with_same_groups(float volume) const;
    };
    using ExternalPurgeKey = std::pair<FillTower::LayerFilamentWipePackingTransition, size_t>;
    bool m_collect_external_purges = false;
    std::map<ExternalPurgeKey, ExternalPurgeEvidence> m_external_purges;
    std::map<std::string, std::string, std::less<>> m_external_audit_replacements;
    void record_external_purge(const FlushReceiver::TransitionPlan& event, double print_z, ExternalPurgeEvidence proof);
    bool prepare_external_purge_reuse(const Print& print,
        const std::map<FillTower::LayerFilamentWipePackingTransition, float>& revised);
    bool update_external_purge_audits(GCodeExportBuffer& buffer);
    std::optional<FillTower::LayerFilamentWipePackingTransition> m_no_tower_idle_change;
    const Print* m_no_tower_thermal_purge_print = nullptr;
    void            _do_export(Print &print, GCodeOutputStream &file, ThumbnailsGeneratorCallback thumbnail_cb, PlateObjectBitmapGeneratorCallback plate_object_bitmap_cb);

    static std::vector<LayerToPrint>        		                   collect_layers_to_print(const PrintObject &object, PrintStep warning_step);
    static std::vector<std::pair<coordf_t, std::vector<LayerToPrint>>> collect_layers_to_print(const Print &print, PrintStep warning_step);

    std::string generate_skirt(const Print&                     print,
                               const ExtrusionEntityCollection& skirt,
                               const Point&                     offset,
                               const LayerTools&                layer_tools,
                               const Layer&                     layer,
                               unsigned int                     extruder_id,
                               std::vector<coordf_t>&            skirt_done);
    std::string generate_object_skirt_group(const Print&       print,
                                             const PrintObject& object,
                                             size_t             instance_id,
                                             const LayerTools&  layer_tools,
                                             const Layer&       layer,
                                             unsigned int       extruder_id);

    struct ExportTransactionBinding {
        const FilamentChangeTopology *topology;
        const WipeTower::ExecutionTransaction *output = nullptr;
    };
    using ExportTransactionIndex = std::unordered_map<MultiDiameter::PlanId, ExportTransactionBinding>;

    LayerResult process_execution_event(const Print& print, size_t event_index, const ExportTransactionIndex& transactions);
    int filament_print_temperature(unsigned filament, bool bed_contact) const;
    std::optional<int> last_deposition_temperature(unsigned filament) const;
    void track_execution_temperature(const std::string& script, unsigned filament, bool selected);
    std::string execution_toolchange_retract(size_t event_index, std::function<std::string(double)>& wipe_before_toolchange);
    std::string execution_wipe_nozzle_on_tower(size_t event_index, double minimum_exit_z);
    std::string begin_execution_object(const PrintObject& object, size_t instance_index);
    std::string end_execution_object();
    std::string& object_end_gcode(std::string& gcode);
    void add_travel_object_labels(std::string& gcode);

    LayerResult process_layer(
        const Print                     &print,
        // Set of object & print layers of the same PrintObject and with the same print_z.
        const std::vector<LayerToPrint> &layers,
        const LayerTools  				&layer_tools,
        const bool                       last_layer,
		// Pairs of PrintObject index and its instance index.
		const std::vector<const PrintInstance*> *ordering,
        // If set to size_t(-1), then print all copies of all objects.
        // Otherwise print a single copy of a single object.
        const size_t                     single_object_idx = size_t(-1),
        // BBS
        const bool                       prime_extruder = false,
        const size_t                     layer_extruder_begin = 0,
        const size_t                     layer_extruder_end = size_t(-1),
        const SolidSkeletonLayerTaskMode solid_skeleton_task_mode = SolidSkeletonLayerTaskMode::Normal,
        ProcessLayerIslandCache* island_cache = nullptr);
    // Build an export-local executable view before any original paths are
    // withheld. Invalid/stale/conditionally skipped candidates return their
    // credit to external purge; source geometry remains untouched.
    FlushReceiver::LayerPlan prepare_flush_receiver_plan(
        const Print& print, const std::vector<LayerToPrint>& layers, const LayerTools& layer_tools,
        const FlushReceiver::LayerPlan& planned, double print_z);
    std::string travel_to_internal_flush_receiver(const Print& print, const FlushReceiver::ReceiverReservation& receiver);
    std::string emit_flush_receivers(const Print& print, const LayerTools& layer_tools,
        const FlushReceiver::TransitionPlan& transition);
    std::string tree_protection_output_boundary(const ExtrusionEntity* entity, bool complete);
    double verify_native_support_motion(std::string_view output, const Vec3d& physical_start,
        double e_start, double initial_retracted, unsigned int tool);

    // ----- Mixed sub-layer extrusion (phase A: minimal port from Bambu) -----
    // Emits the per-sublayer extrusions for the MixedSubLayerGroup structures
    // attached to `layer_tools`.  Called once at layer-level (outside the
    // main extruder loop) so the GCODE-SL block and the per-sublayer tool
    // changes are not skipped by any `continue` paths inside that loop.
    //
    // Phase A is a data-flow validation no-op: it logs the layer's mixed
    // group count and exits.  Phase B will actually emit the G-code.
    void            process_mixed_sublayers(
        const Print                     &print,
        const std::vector<LayerToPrint> &layers,
        const LayerTools                &layer_tools,
        coordf_t                         print_z,
        std::string                     &gcode);
    // Process all layers of all objects (non-sequential mode) with a parallel pipeline:
    // Generate G-code, run the filters (vase mode, cooling buffer), run the G-code analyser
    // and export G-code into file.
    void process_layers(
        const Print                                                         &print,
        const ToolOrdering                                                  &tool_ordering,
        const std::vector<const PrintInstance*>                             &print_object_instances_ordering,
        const std::vector<std::pair<coordf_t, std::vector<LayerToPrint>>>   &layers_to_print,
        GCodeOutputStream                                                   &output_stream);
    // Process all layers of a single object instance (sequential mode) with a parallel pipeline:
    // Generate G-code, run the filters (vase mode, cooling buffer), run the G-code analyser
    // and export G-code into file.
    void process_layers(
        const Print                             &print,
        const ToolOrdering                      &tool_ordering,
        std::vector<LayerToPrint>                layers_to_print,
        const size_t                             single_object_idx,
        GCodeOutputStream                       &output_stream,
        // BBS
        const bool                               prime_extruder = false);

    //BBS
    void check_placeholder_parser_failed();
    size_t cur_extruder_index() const;

    void            set_last_pos(const Point &pos) { m_last_pos = pos; m_last_pos_defined = true; }
    bool            last_pos_defined() const { return m_last_pos_defined; }
    void            set_extruders(const std::vector<unsigned int> &extruder_ids);
    std::string     preamble();
    // BBS
    std::string     change_layer(coordf_t print_z, bool toolchange = false);
    // Orca: pass the complete collection of region perimeters to the extrude loop to check whether the wipe before external loop
    // should be executed
    std::string     extrude_entity(const ExtrusionEntity &entity, std::string description = "", double speed = -1., const ExtrusionEntitiesPtr& region_perimeters = ExtrusionEntitiesPtr());
    // Orca: pass the complete collection of region perimeters to the extrude loop to check whether the wipe before external loop
    // should be executed
    std::string     extrude_loop(ExtrusionLoop loop, std::string description, double speed = -1., const ExtrusionEntitiesPtr& region_perimeters = ExtrusionEntitiesPtr());
    std::string     extrude_multi_path(ExtrusionMultiPath multipath, std::string description = "", double speed = -1.);
    std::string     extrude_path(ExtrusionPath path, std::string description = "", double speed = -1.);

    // smooth speed function
    void           smooth_speed_discontinuity_area(ExtrusionPaths& paths);
    ExtrusionPaths merge_same_speed_paths(const ExtrusionPaths& paths);

    // Extruding multiple objects with soluble / non-soluble / combined supports
    // on a multi-material printer, trying to minimize tool switches.
    // Following structures sort extrusions by the extruder ID, by an order of objects and object islands.
    struct ObjectByExtruder
    {
        ObjectByExtruder() : support(nullptr), support_extrusion_role(erNone) {}
        const ExtrusionEntityCollection  *support;
        // erSupportMaterial / erSupportMaterialInterface / erSupportTransition or erMixed.
        ExtrusionRole                     support_extrusion_role;

        struct Island
        {
            struct Region {
            	// Non-owned references to LayerRegion::perimeters::entities
            	// std::vector<const ExtrusionEntity*> would be better here, but there is no way in C++ to convert from std::vector<T*> std::vector<const T*> without copying.
                ExtrusionEntitiesPtr perimeters;
            	// Non-owned references to LayerRegion::fills::entities
                ExtrusionEntitiesPtr infills;

                std::vector<const WipingExtrusions::ExtruderPerCopy*> infills_overrides;
                std::vector<const WipingExtrusions::ExtruderPerCopy*> perimeters_overrides;

	            enum Type {
	            	PERIMETERS,
	            	INFILL,
	            };

                // Appends perimeter/infill entities and writes don't indices of those that are not to be extruder as part of perimeter/infill wiping
                void append(const Type type, const ExtrusionEntityCollection* eec, const WipingExtrusions::ExtruderPerCopy* copy_extruders);
            };


            std::vector<Region> by_region;                                    // all extrusions for this island, grouped by regions

            // Fills in by_region_per_copy_cache and returns its reference.
            const std::vector<Region>& by_region_per_copy(std::vector<Region> &by_region_per_copy_cache, unsigned int copy, unsigned int extruder, bool wiping_entities = false) const;
        };
        std::vector<Island>         islands;
    };

	struct InstanceToPrint
	{
		InstanceToPrint(ObjectByExtruder &object_by_extruder, size_t layer_id, const PrintObject &print_object, size_t instance_id, size_t label_object_id) :
			object_by_extruder(object_by_extruder), layer_id(layer_id), print_object(print_object), instance_id(instance_id), label_object_id(label_object_id) {}

		// Repository
		ObjectByExtruder		&object_by_extruder;
		// Index into std::vector<LayerToPrint>, which contains Object and Support layers for the current print_z, collected for a single object, or for possibly multiple objects with multiple instances.
		const size_t       		 layer_id;
		const PrintObject 		&print_object;
		// Instance idx of the copy of a print object.
		const size_t			 instance_id;
        //BBS: Unique id to label object to support skiping during printing
        const size_t             label_object_id;
	};

	std::vector<InstanceToPrint> sort_print_object_instances(
		std::vector<ObjectByExtruder> 					&objects_by_extruder,
		// Object and Support layers for the current print_z, collected for a single object, or for possibly multiple objects with multiple instances.
		const std::vector<LayerToPrint> 				&layers,
		// Ordering must be defined for normal (non-sequential print).
		const std::vector<const PrintInstance*>     	*ordering,
		// For sequential print, the instance of the object to be printing has to be defined.
		const size_t                     				 single_object_instance_idx);

    std::string     extrude_perimeters(const Print& print, const std::vector<ObjectByExtruder::Island::Region>& by_region, bool is_first_layer, bool is_infill_first);
    std::string     extrude_skin(const Print& print, const std::vector<ObjectByExtruder::Island::Region>& by_region);
    using NoWipeTowerPrintStartOverride = Slic3r::NoWipeTowerPrintStartOverride;
    std::string     extrude_infill(const Print& print, const std::vector<ObjectByExtruder::Island::Region>& by_region, bool ironing, double speed = -1., bool use_skeleton_wipe_line_width = false, bool use_skeleton_wipe_speed = false, const NoWipeTowerPrintStartOverride* print_start = nullptr);
    using SupportSourceMap = std::map<const ExtrusionEntity*, ExtrusionEntity*>;
    std::string extrude_support(const ExtrusionEntityCollection& support_fills, const ExtrusionRole support_extrusion_role,
                               const SupportSourceMap* source_entities = nullptr);

    // ----- Mixed sub-layer emission (phase B) -----
    // Emit the per-sublayer G-code for a single mixed-color slot inside
    // process_layer().  Splits the layer into N sub-layers (one per
    // component of `grp.components_1based`) and for each sub-layer:
    //   1) emits the tool change via set_extruder (wipe tower integration
    //      is handled at the layer boundary, not per sub-layer);
    //   2) sets m_sub_layer_flow_ratio / m_sub_layer_height / m_nominal_z
    //      so the regular extrude_perimeters / extrude_infill path
    //      applies the (sub_h / lh) flow scale and the sub-Z;
    //   3) calls extrude_perimeters and extrude_infill for the
    //      components of the mixed slot in `by_extruder[virtual_slot]`.
    //
    // Returns the concatenated G-code to be appended to the main layer
    // G-code.  The caller is responsible for the surrounding state
    // (m_config, m_layer, m_wipe_tower) and for emitting the layer
    // boundary before / after.
    //
    // Declared *after* ObjectByExtruder so the std::map<..., std::vector<ObjectByExtruder>>
    // signature compiles cleanly; previous incarnations placed this near
    // process_mixed_sublayers and triggered C3203 from the other TUs that
    // include GCode.hpp before ObjectByExtruder is in scope.
    std::string process_layer_sublayer_emission(
        const Print                              &print,
        const std::vector<LayerToPrint>          &layers,
        const LayerTools                         &layer_tools,
        const std::map<unsigned int, std::vector<ObjectByExtruder>> &by_extruder,
        const LayerTools::MixedSubLayerGroup     &grp,
        unsigned int                              virtual_slot_1based,
        coordf_t                                  print_z,
        coordf_t                                  layer_height);

    // BBS
    LiftType to_lift_type(ZHopType z_hop_types);
    LiftType auto_lift_type(const Point& start, const Point& end);
    bool retraction_lift_allowed() const;
    std::string lift_for_retraction(bool toolchange, LiftType lift_type, double limit_speed);
    std::string leave_wiped_tower(const Print& print, const Point& wipe_start, const Point& forward_limit,
                                 const Point& next_target, double tower_z, double model_z, const std::optional<Point>& purge_entry,
                                 double minimum_exit_z = 0.);

    // Orca migration: use instance identity for transitional Brim ownership;
    // object-keyed maps remain available to legacy callers.
    std::set<ObjectInstanceID>      m_objsWithBrim; // indicates instances with brim
    std::set<ObjectInstanceID>      m_objSupportsWithBrim; // indicates instances with support brim
    // Cache for custom seam enforcers/blockers for each layer.
    SeamPlacer                          m_seam_placer;

    ExtrusionQualityEstimator m_extrusion_quality_estimator;


    /* Origin of print coordinates expressed in unscaled G-code coordinates.
       This affects the input arguments supplied to the extrude*() and travel_to()
       methods. */
    Vec2d                               m_origin;
    bool                                m_belt;
    Vec2d                               m_powerPos;
    FullPrintConfig                     m_config;
    std::unique_ptr<FlushReceiver::ExportSession> m_flush_receiver;
    DynamicConfig                       m_calib_config;
    // scaled G-code resolution
    double                              m_scaled_resolution;
    GCodeWriter                         m_writer;
    ZaaTaskContext                      m_zaa_task_context;
    unsigned int                        m_zaa_expected_extruder_id{0};

    struct PlaceholderParserIntegration {
        void reset();
        void init(const GCodeWriter &config);
        void update_from_gcodewriter(const GCodeWriter &writer);
        void validate_output_vector_variables();

        PlaceholderParser                   parser;
        // For random number generator etc.
        PlaceholderParser::ContextData      context;
        // Collection of templates, on which the placeholder substitution failed.
        std::map<std::string, std::string>  failed_templates;
        // Input/output from/to custom G-code block, for returning position, retraction etc.
        DynamicConfig                       output_config;
        ConfigOptionFloats                 *opt_position { nullptr };
        ConfigOptionFloat                  *opt_zhop { nullptr };
        ConfigOptionFloats                 *opt_e_position { nullptr };
        ConfigOptionFloats                 *opt_e_retracted { nullptr };
        ConfigOptionFloats                 *opt_e_restart_extra { nullptr };
        ConfigOptionFloats                 *opt_extruded_volume { nullptr };
        ConfigOptionFloats                 *opt_extruded_weight { nullptr };
        ConfigOptionFloat                  *opt_extruded_volume_total { nullptr };
        ConfigOptionFloat                  *opt_extruded_weight_total { nullptr };
        // Caches of the data passed to the script.
        size_t                              num_extruders;
        std::vector<double>                 position;
        std::vector<double>                 e_position;
        std::vector<double>                 e_retracted;
        std::vector<double>                 e_restart_extra;
    } m_placeholder_parser_integration;

    OozePrevention                      m_ooze_prevention;
    Wipe                                m_wipe;
    AvoidCrossingPerimeters             m_avoid_crossing_perimeters;
    RetractWhenCrossingPerimeters       m_retract_when_crossing_perimeters;

    // Per-export, per-layer query data; travel and exact clipping stay per call.
    struct OverhangQueryCache {
        struct ObjectGeometry {
            bool ready = false;
            std::vector<const ExPolygon*> polygons;
            AABBTreeIndirect::Tree<2, coord_t> tree;
        };
        const Layer* layer = nullptr;
        bool ready = false;
        std::vector<LayerPtrs> layers;
        std::vector<BoundingBox> bounds;
        std::vector<Points> shifts;
        std::vector<size_t> order;
        std::vector<ObjectGeometry> geometry;
    };
    OverhangQueryCache m_overhang_query;

    bool                                m_enable_loop_clipping;
    // If enabled, the G-code generator will put following comments at the ends
    // of the G-code lines: _EXTRUDE_SET_SPEED, _WIPE, _OVERHANG_FAN_START, _OVERHANG_FAN_END
    // Those comments are received and consumed (removed from the G-code) by the CoolingBuffer.pm Perl module.
    bool                                m_enable_cooling_markers;

    bool m_enable_exclude_object;
    std::vector<size_t> m_label_objects_ids;
    std::string _encode_label_ids_to_base64(std::vector<size_t> ids);

    // Creality: id/name mapping for the exclude-object feature (Klipper flavor only), handed to GCodeProcessor
    // before the body is analyzed. END_POS and END_OFFSET (and the trailing block) are filled by GCodeProcessor.
    std::vector<ExcludeObjectEndInfo> m_exclude_object_end_infos;
    // Orca
    bool m_is_overhang_fan_on;
    bool m_is_supp_interface_fan_on;
    // Markers for the Pressure Equalizer to recognize the extrusion type.
    // The Pressure Equalizer removes the markers from the final G-code.
    bool                                m_enable_extrusion_role_markers;
    // Keeps track of the last extrusion role passed to the processor
    ExtrusionRole                       m_last_processor_extrusion_role;
    // How many times will change_layer() be called?
    // change_layer() will update the progress bar.
    unsigned int                        m_layer_count;
    // Progress bar indicator. Increments from -1 up to layer_count.
    int                                 m_layer_index;
    // Current layer processed. In sequential printing mode, only a single copy will be printed.
    // In non-sequential mode, all its copies will be printed.
    const Layer*                        m_layer;
    const MultiDiameter::PreparedExecutionInput* m_execution_input = nullptr;
    std::unordered_set<MultiDiameter::PlanId> m_execution_transactions_emitted;
    // Native writer volume already belongs to total usage; this only classifies tower usage.
    std::unordered_map<unsigned, double> m_execution_tower_volumes;
    std::vector<size_t> m_execution_printed_tower_events;
    std::optional<size_t> m_execution_first_purge_event;
    size_t m_execution_tower_run_end = 0; // Look ahead once per contiguous run of tower paths.
    std::optional<bool> m_execution_bed_contact;
    // Last confirmed print target for the active material only. A return to an idle nozzle must re-establish it.
    using ExecutionTemperature = std::tuple<unsigned, unsigned, float>; // Filament, physical nozzle, degrees C.
    std::optional<ExecutionTemperature> m_execution_temperature;
    // Layer scripts may reset the active target before the outgoing filament is parked.
    std::optional<ExecutionTemperature> m_last_deposition_temperature;
    std::optional<double> m_execution_print_z;
    size_t m_execution_display_layer = 0;
    // Original live identities match set_object_info(); shadow geometry has no labels.
    const PrintObject* m_execution_labeled_object = nullptr;
    size_t m_execution_labeled_instance = 0;
    // The first travel decides the previous object's final retract, after choosing the seam.
    std::string m_execution_object_tail;
    std::unordered_map<unsigned, std::pair<int, double>> m_execution_material_stages;
    std::map<std::pair<size_t, MultiDiameter::PlanId>, ExtrusionEntitiesPtr> m_execution_perimeter_neighbors;
    std::map<std::pair<size_t, size_t>, ExPolygons> m_execution_support_footprints; // Object ID and actual floor layer.
    const Layer *m_execution_avoid_layer = nullptr;
    std::optional<int> m_execution_material_layer;
    bool m_execution_force_z_after_macro = false;
    // Export-local cache. m_layer geometry and risk snapshots are immutable during export.
    const Layer*                        m_support_risk_mask_layer = nullptr;
    std::vector<SupportRisk::ProtectionZone> m_support_risk_zones;
    double                              m_support_risk_departure_factor = 1.;
    double                              support_risk_factor(const Polyline&, double bead_width_mm = 0.);
    std::shared_ptr<TimeFlushToolchanges> m_time_flush_toolchanges;
    int m_last_time_flush_toolchange = -1;
    std::shared_ptr<TimeFlushToolchange> m_model_time_flush;
    std::string discard_unprinted_model_time_flush();
    std::string record_no_tower_idle_change(unsigned int tool, coordf_t print_z);
    std::string begin_model_time_flush(unsigned int tool, coordf_t print_z);
    // Set only while an ObjectByExtruder perimeter region is being emitted.
    // It preserves the virtual Texture Mapping runtime ID in m_config while
    // generated paths continue to route through their physical tool override.
    const PrintRegion*                  m_active_print_region { nullptr };

    struct IndexedLayerRegion {
        const LayerRegion* first { nullptr };
        bool native_repaired_wall { false };
    };
    // Generator-thread lookup, rebuilt on layer changes and reset for every export.
    const Layer* m_indexed_layer_regions { nullptr };
    std::unordered_map<const PrintRegion*, IndexedLayerRegion> m_layer_region_index;

    // Line-width Texture Mapping builds one immutable material weight field per
    // print/object-layer/region/Zone tuple and shares color-solver candidates
    // across paths. These are execution caches only; they are never persisted.
    const Print*                        m_texture_mapping_line_width_cache_print { nullptr };
    const Layer*                        m_texture_mapping_line_width_cache_layer { nullptr };
    const PrintRegion*                  m_texture_mapping_line_width_cache_region { nullptr };
    uint64_t                            m_texture_mapping_line_width_cache_zone_stable_id { 0 };
    double                              m_texture_mapping_line_width_cache_resolution_mm { 0.0 };
    double                              m_texture_mapping_line_width_cache_line_width_mm { 0.0 };
    std::shared_ptr<TextureMappingLineWidthWeightField> m_texture_mapping_line_width_sampler;
    std::shared_ptr<TextureMappingCandidateSetCache> m_texture_mapping_candidate_cache;
    size_t                              m_texture_mapping_line_width_path_ordinal { 0 };
    bool                                m_texture_mapping_line_width_geometry_warning_published { false };

    bool                                m_time_flush_layer_safe = false;
    bool                                m_time_flush_uses_tower = false;
    struct TimeFlushInfillIslands {
        std::vector<size_t> wide;
        bool pending = false;
    };
    std::map<const Layer*, TimeFlushInfillIslands> m_time_flush_infill_islands;
    std::string time_flush_tower_marker(const Vec2d& target) const;
    std::string time_flush_tower_entry(std::string travel, const Vec3d& departure, bool eligible) const;
    std::string time_flush_infill_marker(ExtrusionRole role);
    // m_layer is an object layer and it is being printed over raft surface.
    bool                                m_object_layer_over_raft;
    //double                              m_volumetric_speed;
    // Support for the extrusion role markers. Which marker is active?
    ExtrusionRole                       m_last_extrusion_role;
    // To ignore gapfill role for retract_lift_enforce
    ExtrusionRole                       m_last_notgapfill_extrusion_role{ erNone };
    bool                                m_flush_into_skeleton_tail_wipe_enabled{ false };
    bool                                m_solid_skeleton_tail_wipe_pending{ false };
    bool                                m_flush_into_skeleton_center_start_enabled{ false };
    // Support for G-Code Processor
    float                               m_last_height{ 0.0f };
    float                               m_last_layer_z{ 0.0f };
    float                               m_max_layer_z{ 0.0f };
    // Printing by object: top of the tallest object already finished, 0 until the first one is done.
    float                               m_finished_objects_max_z{ 0.0f };
    float                               m_last_width{ 0.0f };
    double                              m_skeleton_flush_line_width{ 0.0 };
    bool                                m_skeleton_flush_slowdown_speed_active{ false };
    InfillStartSpeed                    m_infill_start_speed;
    void                                reset_infill_start_speed(unsigned int extruder_id);

#if ENABLE_GCODE_VIEWER_DATA_CHECKING
    double                              m_last_mm3_per_mm;
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING

#if ORCA_CHECK_GCODE_PLACEHOLDERS
    std::map<std::string, std::vector<std::string>> m_placeholder_error_messages;
#endif

    Point                               m_last_pos;
    bool                                m_last_pos_defined;

    std::unique_ptr<GCodeEditor>        m_gcode_editor;
    std::unique_ptr<SpiralVase>         m_spiral_vase;

    std::unique_ptr<PressureEqualizer>  m_pressure_equalizer;

    std::unique_ptr<WipeTowerIntegration> m_wipe_tower;

    std::unique_ptr<SmallAreaInfillFlowCompensator> m_small_area_infill_flow_compensator;

    // Heights (print_z) at which the skirt has already been extruded.
    std::vector<coordf_t>               m_skirt_done;
    // Orca migration: temporary per-group state until InstanceVisit/first_visit owns scheduling.
    std::vector<std::vector<coordf_t>>  m_skirt_group_done;
    // Has the brim been extruded already? Brim is being extruded only for the first object of a multi-object print.
    bool                                m_brim_done;
    // Flag indicating whether the nozzle temperature changes from 1st to 2nd layer were performed.
    bool                                m_second_layer_things_done;
    // Index of a last object copy extruded.
    std::pair<const PrintObject*, Point> m_last_obj_copy;

    int m_timelapse_warning_code = 0;
    bool m_support_traditional_timelapse = true;

    bool m_silent_time_estimator_enabled;

    // Processor
    GCodeProcessor m_processor;

    //some post-processing on the file, with their data class
    std::unique_ptr<FanMover> m_fan_mover;

    std::unique_ptr<SmoothSpeedAcc> m_smoothSpeedAcc;
    std::unique_ptr <FlowTempGraph> m_smoothTemp;

    // BBS
    Print* m_curr_print = nullptr;
    // Actual physical tools, including ImageMap/support/tower rules. Rebuilt
    // for each export after slicing; only read during G-code generation.
    std::vector<unsigned int> m_export_extruders;
    unsigned int m_toolchange_count;
    std::vector<size_t> m_remaining_extruder_segment_uses;
#ifdef SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT
    const PrintObject *m_toolchange_source_object = nullptr;
    const PrintObject *m_toolchange_target_object = nullptr;
#endif // SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT
    coordf_t m_nominal_z;
    // Phase B: per-sublayer extrusion state.  When emitting a mixed-color
    // sublayer we override the extrusion flow and Z for each sub-component
    // (sub_h / lh) and write them onto these members so extrude_perimeters
    // / extrude_infill / set_extruder use the right values for the
    // current sublayer.  Defaults are 1.0 / 0.0 so that the regular
    // (non-sublayer) path sees the previous behaviour byte-identically.
    double m_sub_layer_flow_ratio = 1.0;
    double m_sub_layer_height     = 0.0;
    // A mixed sublayer may be lower than the previously printed island or wipe
    // tower. Defer its Z move until the first path has reached its own XY.
    bool   m_mixed_sublayer_travel_pending = false;
    double m_mixed_sublayer_print_z = 0.0;
    bool m_need_change_layer_lift_z = false;
    int m_start_gcode_filament = -1;
    bool m_solid_skeleton_mode_active = false;
    size_t m_no_wipe_tower_external_flush_count = 0;
    NoWipeTowerPrintStartHistory m_no_wipe_tower_print_start_history;
    coord_t m_no_wipe_tower_print_start_z = std::numeric_limits<coord_t>::min();
    size_t m_no_wipe_tower_print_start_layer = 0;
    bool m_flush_into_skeleton_packing_mode_active = false;
    bool m_no_wipe_tower_no_purge_mode_active = false; // trunk legacy policy only
    size_t m_solid_skeleton_start_corner_index = 0;
    std::map<std::tuple<const PrintObject*, unsigned int, unsigned int, coord_t, coord_t>, size_t> m_solid_skeleton_start_corner_indices;
    bool m_solid_skeleton_prime_entrance_trim_pending = false;
    Point m_solid_skeleton_prime_entrance_start = Point::Zero();
    Point m_solid_skeleton_prime_entrance_toolchange = Point::Zero();
    double m_solid_skeleton_prime_entrance_trim_distance = 0.;
    bool m_pending_skeleton_flush_toolchange = false;
    unsigned int m_pending_skeleton_flush_old_extruder = (unsigned int)-1;
    unsigned int m_pending_skeleton_flush_new_extruder = (unsigned int)-1;
    std::string m_pending_skeleton_flush_suffix_gcode;
    std::string m_pending_skeleton_flush_toolchange_gcode;
    bool m_pending_skeleton_flush_return_position_valid = false;
    Vec3d m_pending_skeleton_flush_return_position = Vec3d::Zero();
    std::function<std::string()> m_pending_skeleton_flush_gcode_generator;
    float m_pending_skeleton_flush_generator_volume = 0.f;
    bool  m_pending_skeleton_flush_wipe_wall_box_valid = false;
    Vec2d m_pending_skeleton_flush_wipe_wall_box[4];
    double m_pending_skeleton_flush_wipe_wall_print_z = -1.;
    float  m_pending_skeleton_flush_wipe_wall_layer_height = 0.f;
    bool  m_pending_skeleton_flush_wipe_wall_avoid_box_valid = false;
    Vec2d m_pending_skeleton_flush_wipe_wall_avoid_box[4];
    bool  m_pending_skeleton_flush_wipe_wall_start_pos_valid = false;
    Vec2d m_pending_skeleton_flush_wipe_wall_start_pos = Vec2d::Zero();
    bool  m_pending_skeleton_flush_wipe_wall_approach_pos_valid = false;
    Vec2d m_pending_skeleton_flush_wipe_wall_approach_pos = Vec2d::Zero();

    double m_last_flow = 0.0f;
    double m_last_time = 0.0f;
    int m_currentExtruder = 0;
    int m_temperature = 0;

    std::string m_gcode_uuid = "";

    std::set<unsigned int>                  m_initial_layer_extruders;
    // BBS
    int get_bed_temperature(const int extruder_id, const bool is_first_layer, const BedType bed_type,
        const std::vector<unsigned int>* extruder_ids = nullptr) const;

    struct TextureMappingLineWidthPathContext;
    std::string _extrude(const ExtrusionPath &path, std::string description = "", double speed = -1,
                         const TextureMappingLineWidthPathContext *texture_context = nullptr,
                         const ExtrusionPath *previous_path = nullptr, const ExtrusionPath *next_path = nullptr);
    void _extrude_to(std::string &gcode, const ExtrusionPath &path, std::string description, double speed,
                     const TextureMappingLineWidthPathContext *texture_context = nullptr,
                     const ExtrusionPath *previous_path = nullptr, const ExtrusionPath *next_path = nullptr);
    std::string set_wipe_tower_print_acceleration();
    std::string inject_wipe_tower_print_acceleration(std::string tower_gcode);
    ExtrusionPaths set_speed_transition(ExtrusionPaths& paths);
    ExtrusionPaths split_and_mapping_speed(
        double& other_path_v, double& final_v, ExtrusionPath& this_path, double max_smooth_length, bool split_from_left = true);
    double get_path_speed(const ExtrusionPath& path);
    double get_overhang_degree_corr_speed(float speed, double path_degree);
    double mapping_speed(double dist);
    double get_speed_coor_x(double speed);
    void print_machine_envelope(GCodeOutputStream &file, Print &print, unsigned int initial_filament);
    void _print_first_layer_bed_temperature(GCodeOutputStream &file, Print &print, const std::string &gcode, unsigned int first_printing_extruder_id, bool wait);
    void _print_first_layer_extruder_temperatures(GCodeOutputStream &file, Print &print, const std::string &gcode, unsigned int first_printing_extruder_id, bool wait, bool current_extruder_only = false);
    // A real toolchange arms one wait at the next non-tower deposition.
    std::optional<unsigned int> m_pending_print_temperature_tool;
    bool m_pending_temperature_wait_on_tower = false;
    // Restore the model layer Z after departure retract/wipe from a low tower.
    bool m_pending_low_tower_z_restore = false;
    bool toolchange_temperature_wait_enabled() const;
    std::string register_toolchange_temperature_waits(std::string& gcode, size_t start, int old_tool, unsigned int new_tool);
    void mark_temperature_wait_on_tower(const WipeTower::ToolChangeResult& tcr);
    std::string take_print_temperature_wait(ExtrusionRole role);
    std::string take_tower_departure_temperature_wait(ExtrusionRole role);
    std::string restore_motion_limits_after_toolchange();

    // On the first printing layer. This flag triggers first layer speeds.
    //BBS
    bool    on_first_layer() const { return m_execution_bed_contact.value_or(m_layer != nullptr && m_layer->id() == 0 && abs(m_layer->bottom_z()) < EPSILON); }
    int layer_id() const {
        if (m_layer == nullptr)
            return -1;
        return m_layer->id();
    }
    // To control print speed of 1st object layer over raft interface.
    bool                                object_layer_over_raft() const { return m_object_layer_over_raft; }

    friend ObjectByExtruder& object_by_extruder(
        std::map<unsigned int, std::vector<ObjectByExtruder>> &by_extruder,
        unsigned int                                           extruder_id,
        size_t                                                 object_idx,
        size_t                                                 num_objects);
    friend std::vector<ObjectByExtruder::Island>& object_islands_by_extruder(
        std::map<unsigned int, std::vector<ObjectByExtruder>>  &by_extruder,
        unsigned int                                            extruder_id,
        size_t                                                  object_idx,
        size_t                                                  num_objects,
        size_t                                                  num_islands);

    friend class OozePrevention;
    friend class Wipe;
    friend class WipeTowerIntegration;
    friend class PressureEqualizer;
    friend class Print;
    friend class SmallAreaInfillFlowCompensator;

    // Immutable source snapshots and triangle Z index belong to one export.
    std::shared_ptr<TextureMappingSurfaceSamplerCache> m_texture_mapping_surface_sampler_cache;
};

std::vector<const PrintInstance*> sort_object_instances_by_model_order(const Print& print, bool init_order = false);

// Export structured time analytics artifacts for a loaded G-code file.
// Returns true if export completed with at least the layer-time file generated.
bool export_layer_time_analytics_for_loaded_gcode(const std::string& gcode_path, const GCodeProcessorResult& result);

}

#endif
