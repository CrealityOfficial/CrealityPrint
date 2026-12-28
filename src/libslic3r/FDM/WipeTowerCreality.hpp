#ifndef WipeTowerCreality_
#define WipeTowerCreality_

#include <tuple>
#include <unordered_set>

#include "libslic3r/Point.hpp"
#include "WipeTowerPreFlush.hpp"
#include "WipeTowerPurge.hpp"
#include "libslic3r/GCode/WipeTower.hpp"
#include "libslic3r/GCode/WipeTower2.hpp"
#include "libslic3r/PrintConfig.hpp"

namespace Slic3r
{

class WipeTowerWriterCreality;
class PrintRegionConfig;
class WipeTowerWriter;

class WipeTowerCreality
{
public:
    friend WipeTowerWriterCreality;
    // Construct ToolChangeResult from current state of WipeTowerCreality and WipeTowerWriterCreality.
    // WipeTowerWriterCreality is moved from !
    WipeTower::ToolChangeResult construct_tcr(WipeTowerWriterCreality& writer,
								   bool priming,
                                   size_t old_tool,
								   bool is_finish,
                                   float purge_volume,
								   bool is_tool_change = false) const;
    WipeTower::ToolChangeResult construct_block_tcr(
        WipeTowerWriterCreality& writer, bool priming, size_t filament_id, bool is_finish = false) const;
	// x			-- x coordinates of wipe tower in mm ( left bottom corner )
	// y			-- y coordinates of wipe tower in mm ( left bottom corner )
	// width		-- width of wipe tower in mm ( default 60 mm - leave as it is )
	// wipe_area	-- space available for one toolchange in mm
    WipeTowerCreality(const PrintConfig& config,
	          const PrintRegionConfig& default_region_config,
			  int plate_idx, Vec3d plate_origin,
			  const std::vector<std::vector<float>>& wiping_matrix,
			  size_t initial_tool);


	// Set the extruder properties.
    void set_extruder(size_t idx, const PrintConfig& config);
    void plan_idle_purges(const std::vector<float>& timed_volumes, std::vector<float>* normal_volumes);

    // One immutable source plan, one export, and the last generated result.
    // The current result owns the heavy paths and G-code. A bounded second
    // slot handles estimates that alternate between two tower footprints.
    class IdlePurgeCache {
    public:
        size_t reused_layers() const { return reused; }
    private:
        friend class WipeTowerCreality;
        using LayoutKey = std::tuple<size_t, float, float, float, float, float, bool, bool>;
        std::map<LayoutKey, wipe_tower_pre_flush::Layout> layouts;
        size_t layout_bytes = 0;
        size_t layout_hits = 0;
        using State = std::tuple<size_t, unsigned, int, bool, float>;
        struct Layer {
            std::vector<float> inputs;
            State entry{}, exit{};
            std::vector<std::pair<size_t, float>> filament;
            Polylines walls;
            std::vector<int> solid_blocks;
            std::vector<float> finish_depths;
        };
        using Results = std::vector<std::vector<WipeTower::ToolChangeResult>>;
        std::vector<Layer> layers, alternate_layers;
        std::vector<float> envelope, alternate_envelope;
        Results alternate;
        size_t reused = 0;
        const Results::value_type* result_data = nullptr;
        void select_envelope(std::vector<float> key, Results& previous);
    };
    void regenerate_idle_purges(const std::vector<float>& timed_volumes,
                                std::vector<std::vector<WipeTower::ToolChangeResult>>& result,
                                IdlePurgeCache& cache);


	// Appends into internal structure m_plan containing info about the future wipe tower
	// to be used before building begins. The entries must be added ordered in z.
    void plan_toolchange(float        z_par,
                         float        layer_height_par,
                         unsigned int old_tool,
                         unsigned int new_tool,
                         float        wipe_volume       = 0.f,
                         float        purge_volume      = 0.f,
                         bool         flush_into_skeleton = false,
                         bool         round_wipe_wall     = false,
                         bool         extra_interlayer_wipe = false);
    void plan_toolchange(float        z_par,
                         float        layer_height_par,
                         unsigned int old_tool,
                         unsigned int new_tool,
                         float        wipe_volume,
                         float        purge_volume,
                         bool         flush_into_skeleton,
                         bool         round_wipe_wall,
                         const std::optional<FilamentChangeTopology>& topology);

    size_t planned_layer_count() const { return m_plan.size(); }
    size_t current_layer_change_count() const { return m_plan.empty() ? 0 : m_plan.back().tool_changes.size(); }
    void mark_current_layer_shared() { m_plan.back().shared_by_print_layers = true; }

	// Iterates through prepared m_plan, generates ToolChangeResults and appends them to "result"
	void generate(std::vector<std::vector<WipeTower::ToolChangeResult>> &result);

    // An active-tool tower follows model extrusion without changing or purging filament.
    void plan_active_tool_layer(float print_z, float layer_height, unsigned int tool);

    // Plan dimensions without emitting G-code. Used with representative layers by
    // the pre-slice preview, and by generate() with the actual tool-change plan.
    void prepare_layout();
    std::map<float, Polylines> preview_outer_wall();

    float get_depth() const { return m_wipe_tower_depth; }
	std::vector<std::pair<float, float>> get_z_and_depth_pairs() const;
    float get_brim_width() const { return m_wipe_tower_brim_width_real; }
	float get_wipe_tower_height() const { return m_wipe_tower_height; }
    BoundingBoxf                         get_bbx() const
    {

        if (m_outer_wall.empty())
            return BoundingBoxf({Vec2d(0, 0)});
        BoundingBox  box = get_extents(m_outer_wall.begin()->second);
        BoundingBoxf res = BoundingBoxf(unscale(box.min), unscale(box.max));
        return res;
    }
    const std::map<float, Polylines>& get_outer_wall() const { return m_outer_wall; }
    Polygon  get_wipe_tower_stable_cone() const { return m_wipe_tower_stable_cone; }

	void set_last_layer_extruder_fill(bool extruder_fill)
    {
        if (!m_plan.empty()) {
            m_plan.back().extruder_fill = extruder_fill;
        }
    }

	// Switch to a next layer.
	void set_layer(
		// Print height of this layer.
		float print_z,
		// Layer height, used to calculate extrusion the rate.
		float layer_height,
		// Maximum number of tool changes on this layer or the layers below.
		size_t max_tool_changes,
		// Is this the first layer of the print? In that case print the brim first. (OBSOLETE)
		bool /*is_first_layer*/,
		// Is this the last layer of the waste tower?
		bool is_last_layer)
	{
		m_z_pos 				= print_z;
		m_layer_height			= layer_height;
		m_depth_traversed  = 0.f;
        m_current_layer_finished = false;


        // Advance m_layer_info iterator, making sure we got it right
		while (!m_plan.empty() && m_layer_info->z < print_z - WT_EPSILON && m_layer_info+1 != m_plan.end())
			++m_layer_info;

		//m_current_shape = (! this->is_first_layer() && m_current_shape == SHAPE_NORMAL) ? SHAPE_REVERSED : SHAPE_NORMAL;
        m_current_shape = SHAPE_NORMAL;
		if (this->is_first_layer()) {
            m_num_layer_changes = 0;
            m_num_tool_changes 	= 0;
        } else
            ++ m_num_layer_changes;

        // Extrusion is resolved per path/tool, including deferred block fills.
	}

	// Return the wipe tower position.
	const Vec2f& 		 position() const { return m_wipe_tower_pos; }
	// Return the wipe tower width.
	float     		 width()    const { return m_wipe_tower_width; }
	// The wipe tower is finished, there should be no more tool changes or wipe tower prints.
	bool 	  		 finished() const { return m_max_color_changes == 0; }

	// Returns gcode for a toolchange and a final print head position.
	// On the first layer, extrude a brim around the future wipe tower first.
    WipeTower::ToolChangeResult tool_change(size_t new_tool, bool extrude_perimeter = false, bool first_toolchange_to_nonsoluble = false);

	// Fill the unfilled space with a sparse infill.
	// Call this method only if layer_finished() is false.
    WipeTower::ToolChangeResult finish_layer(bool extruder_perimeter = true, bool extruder_fill = true);

	// Is the current layer finished?
	bool 			 layer_finished() const {
        return m_current_layer_finished;
	}

    std::vector<float> get_used_filament() const { return m_used_filament_length; }
    int get_number_of_toolchanges() const { return m_num_tool_changes; }

    struct FilamentParameters {
        std::string 	    material = "PLA";
        bool                is_soluble = false;
        int  			    temperature = 0;
        int  			    first_layer_temperature = 0;
        float               ramming_line_width_multiplicator = 1.f;
        float               ramming_step_multiplicator = 1.f;
        float               max_e_speed = std::numeric_limits<float>::max();
        float               pre_flush_max_e_speed = 0.f; // 0 keeps the original coarse speed.
        std::vector<float>  ramming_speed;
        float               nozzle_diameter;
        float               perimeter_width;
        float               max_layer_height;
        float               filament_area;
        float               pre_flush_volume = 0.f;
        float               idle_purge_minutes = 0.f;
        float               idle_purge_volume = 0.f;
        int                 category;
        float               retract_length;
        float               retraction_minimum_travel = 0.f;
        float               retract_restart_extra = 0.f;
        float               retract_speed;
        float               wipe_dist;
    };


public:
    void set_filament_categories(const std::vector<int>& filament_categories) { m_filament_categories = filament_categories; };
    void generate_wipe_tower_blocks();
    void reset_block_status();
    bool is_in_same_extruder(int filament_id_1, int filament_id_2);
    WipeTower::WipeTowerBlock* get_block_by_category(int filament_adhesiveness_category, bool create);
    void add_depth_to_block(int filament_id, int filament_adhesiveness_category, float depth, bool is_nozzle_change = false);
    int  get_filament_category(int filament_id);
    void update_all_layer_depth(float wipe_tower_depth);
    int  get_wall_filament_for_all_layer();
    bool is_valid_last_layer(int tool) const;
    WipeTower::ToolChangeResult extra_interlayer_wipe(WipeTower::WipeTowerBlock& block, int filament_id);
    WipeTower::ToolChangeResult finish_block(const WipeTower::WipeTowerBlock& block, int filament_id, bool extrude_fill = true);
    WipeTower::ToolChangeResult finish_block_solid(const WipeTower::WipeTowerBlock& block,
                                                   int                   filament_id,
                                                   bool                  extrude_fill    = true,
                                                   bool                  interface_solid = false);
    WipeTower::ToolChangeResult finish_layer_new(bool extrude_perimeter = true, bool extrude_fill = true,
                                                 bool extrude_fill_wall = true, bool continuous_serpentine = false);
    Vec2f                       get_next_pos(const WipeTower::box_coordinates& cleaning_box, float wipe_length, size_t tool);
    WipeTower::box_coordinates layer_wall_box(float perimeter_width, bool sparse_fill) const;
    Vec2f adjust_corner_rib_entry(const Vec2f& entry, const WipeTower::box_coordinates& cleaning_box, size_t tool);

	Polygon generate_support_wall_new(WipeTowerWriterCreality&          writer,
                                      const WipeTower::box_coordinates& wt_box,
                                      double                 feedrate,
                                      bool                   first_layer,
                                      bool                   cone_wall,
                                      bool                   extrude_perimeter,
                                      bool                   skip_points);
    Polygon generate_cone_polygon(const WipeTower::box_coordinates& wt_box);
    Polygon generate_rectange_polygon(const Vec2f& wt_box_min, const Vec2f& wt_box_max, bool for_fillet = false);

	std::vector<int>                                    m_filament_categories;
    std::vector<WipeTower::WipeTowerBlock>              m_wipe_tower_blocks;
    std::vector<int>                                    m_filament_map;
    std::vector<std::vector<WipeTower::BlockDepthInfo>> m_all_layers_depth;
    size_t                                              m_cur_layer_id = size_t(-1);
    std::vector<double>                                 m_printable_height;
    std::vector<int>                                    m_last_layer_id;
    float                                               m_max_speed = 5400.f; // the maximum printing speed on the prime tower.
    std::vector<Vec2f>                                  m_wall_skip_points;
    std::map<float, Polylines>                          m_outer_wall;

private:
	enum wipe_shape // A fill-in direction
	{
		SHAPE_NORMAL = 1,
		SHAPE_REVERSED = -1
	};

    const float Width_To_Nozzle_Ratio = 1.25f; // desired line width (oval) in multiples of nozzle diameter - may not be actually neccessary to adjust
    const float WT_EPSILON            = 1e-3f;
    float perimeter_width_for_tool(size_t tool) const { return m_filpar.at(tool).perimeter_width; }
    float sparse_grid_spacing() const;
    WipeTowerPurge purge_lines() const { return {m_extra_flow, m_extra_spacing}; }
    float extrusion_flow_for_width(size_t tool, float height, float width) const {
        return height * (width - height * (1.f - float(M_PI) / 4.f)) / m_filpar.at(tool).filament_area;
    }
    float extrusion_flow_for_tool(size_t tool, float height) const {
        return extrusion_flow_for_width(tool, height, perimeter_width_for_tool(tool));
    }
    // Common clearance only; it must never determine another tool's extrusion.
    float wipe_inset(size_t tool, bool first_layer) const {
        return 0.5f * (m_layout_width + purge_lines().width(perimeter_width_for_tool(tool), first_layer));
    }
    float wipe_padding(size_t tool, bool first_layer) const {
        return 0.5f * std::max(0.f, m_layout_width - perimeter_width_for_tool(tool)) *
               (first_layer ? 1.f : std::max(1.f, m_extra_flow));
    }

	bool   m_uniform_tower_depth = false;
    Vec2f  m_wipe_tower_pos; 			// Left front corner of the wipe tower in mm.
	float  m_wipe_tower_width; 			// Width of the wipe tower.
	float  m_wipe_tower_depth 	= 0.f; 	// Depth of the wipe tower
	float  m_wipe_tower_height  = 0.f;
	float  m_wipe_tower_cone_angle = 0.f;
    Polygon m_wipe_tower_stable_cone;
    BoundingBox m_base_outer_wall_box; // First structural wall, shifted but not rotated; excludes gaps and brim.
    float  m_wipe_tower_brim_width      = 0.f; 	// Width of brim (mm) from config
    float  m_wipe_tower_brim_width_real = 0.f; 	// Width of brim (mm) after generation
	float  m_wipe_tower_rotation_angle = 0.f; // Wipe tower rotation angle in degrees (with respect to x axis)
    bool   m_wipe_tower_framework       = false;
    bool   m_wipe_tower_rib_wall        = false;
    bool   m_wipe_tower_gap_wall        = false;
    bool   m_use_closed_c_wall         = false;
    std::vector<Polyline> m_closed_c_walls;
    void plan_closed_c_walls();
    float  m_internal_rotation  = 0.f;
	float  m_y_shift			= 0.f;  // y shift passed to writer
	float  m_z_pos 				= 0.f;  // Current Z position.
    float  m_z_offset           = 0.f;  // Z offset.
	float  m_layer_height 		= 0.f; 	// Current layer height.
	size_t m_max_color_changes 	= 0; 	// Maximum number of color changes per layer.
    int    m_old_temperature    = -1;   // To keep track of what was the last temp that we set (so we don't issue the command when not neccessary)
    float  m_travel_speed       = 0.f;
	float  m_infill_speed       = 0.f;
    float  m_wipe_tower_max_purge_speed   = 90.f;
	float  m_perimeter_speed    = 0.f;
    float  m_first_layer_speed  = 0.f;
    size_t m_first_layer_idx    = size_t(-1);

	// G-code generator parameters.
    float           m_bridging                  = 0.f;
    bool            m_no_sparse_layers          = false;
    int             m_wipe_tower_filament        = 0; // 1-based physical filament; 0 is automatic.
    bool            m_adhesion                  = true;
    GCodeFlavor     m_gcode_flavor;

	PrimeTowerEnhanceType m_prime_tower_enhance_type = PrimeTowerEnhanceType::pteCone;
    // Bed properties
    enum {
        RectangularBed,
        CircularBed,
        CustomBed
    } m_bed_shape;
    float m_bed_width; // width of the bed bounding box
    Vec2f m_bed_bottom_left; // bottom-left corner coordinates (for rectangular beds)

	float m_layout_width = 0.4f * Width_To_Nozzle_Ratio; // Maximum base width of tools participating in this tower.

	// Extruder specific parameters.
    std::vector<FilamentParameters> m_filpar;

	// State of the wipe tower generator.
	unsigned int m_num_layer_changes = 0; // Layer change counter for the output statistics.
	unsigned int m_num_tool_changes  = 0; // Tool change change counter for the output statistics.
	///unsigned int 	m_idx_tool_change_in_layer = 0; // Layer change counter in this layer. Counting up to m_max_color_changes.
	bool m_print_brim = true;
	// A fill-in direction (positive Y, negative Y) alternates with each layer.
	wipe_shape   	m_current_shape = SHAPE_NORMAL;
    size_t 	m_current_tool  = 0;
    const std::vector<std::vector<float>> wipe_volumes;

	float           m_depth_traversed = 0.f; // Current y position at the wipe tower.
    bool            m_current_layer_finished = false;
    float           m_extra_flow             = 1.f;
	bool 			m_left_to_right   = true;
	float			m_extra_spacing   = 1.f;
    PrimeTowerStartIroningType m_start_ironing_type = PrimeTowerStartIroningType::ptsiReciprocating;
    float           m_start_offset           = 0.f;
    bool            m_toolchange_at_start    = false;
    float           m_wipe_tower_corner_rib_length = 0.f;

    bool is_first_layer() const { return size_t(m_layer_info - m_plan.begin()) == m_first_layer_idx; }

	// Calculates extrusion flow needed to produce required line width for given layer height
    float extrusion_flow(float layer_height = -1.f) const {
        return extrusion_flow_for_tool(m_current_tool, layer_height < 0.f ? m_layer_height : layer_height);
    }

	// Calculates length of extrusion line to extrude given volume
	float volume_to_length(float volume, float line_width, float layer_height) const {
		return std::max(0.f, volume / (layer_height * (line_width - layer_height * (1.f - float(M_PI) / 4.f))));
	}

	// Calculates depth for all layers and propagates them downwards
	void plan_tower();

	// BBS
    WipeTower::box_coordinates align_perimeter(const WipeTower::box_coordinates& perimeter_box);

    // to store information about tool changes for a given layer
	struct WipeTowerInfo{
		struct ToolChange {
            size_t old_tool;
            size_t new_tool;
			float required_depth;
            float ramming_depth;
            float first_wipe_line;
            float wipe_volume;
            float wipe_length;
            size_t idle_purge_event = size_t(-1);
            float idle_purge_volume = 0.f; // Increase over normal tower wiping.
            float timed_purge_volume = 0.f;
            std::optional<wipe_tower_pre_flush::Layout> pre_flush_layout;
            float nozzle_change_depth{0};
            float purge_volume;
            bool  round_wipe_wall{false};
            bool  flush_into_skeleton{false};
            std::optional<FilamentChangeTopology> filament_change_topology;
            float round_wipe_wall_bottom_depth{0.f};
            float round_wipe_wall_top_depth{0.f};
            ToolChange(
                size_t old, size_t newtool, float depth = 0.f, float ramming_depth = 0.f, float fwl = 0.f, float wv = 0.f, float w1 = 0, float pv = 0.f,
                bool flush_skeleton = false, bool round_wall = false,
                const std::optional<FilamentChangeTopology>& topology = std::nullopt)
                : old_tool{old}
                , new_tool{newtool}
                , required_depth{depth}
                , ramming_depth{ramming_depth}
                , first_wipe_line{fwl}
                , wipe_volume{wv}
                , wipe_length{w1}
                , purge_volume{ pv }
                , round_wipe_wall{round_wall}
                , flush_into_skeleton{flush_skeleton}
                , filament_change_topology{topology}
            {}
		};
		float z;		// z position of the layer
		float height;	// layer height
		float depth;	// depth of the layer based on all layers above
		float extra_spacing;
        bool  extruder_fill{true};
        bool  shared_by_print_layers{false};
        bool  round_wipe_wall{false};
        bool  extra_interlayer_wipe{false};
        float extra_interlayer_wipe_volume{0.f};
        float extra_interlayer_wipe_depth{0.f};
        float extra_interlayer_wipe_start_depth{0.f};
        size_t extra_interlayer_wipe_tool{size_t(-1)};
        std::optional<size_t> active_tower_tool;
		float toolchanges_depth() const { float sum = 0.f; for (const auto &a : tool_changes) sum += a.required_depth; return sum; }

		std::vector<ToolChange> tool_changes;

		WipeTowerInfo(float z_par, float layer_height_par)
			: z{z_par}, height{layer_height_par}, depth{0}, extra_spacing{1.f} {}
	};

    WipeTower::ToolChangeResult generate_tool_change(size_t tool, bool extrude_perimeter,
                                                     bool first_toolchange_to_nonsoluble,
                                                     const WipeTowerInfo::ToolChange* planned);

	std::vector<WipeTowerInfo> m_plan; 	// Stores information about all layers and toolchanges for the future wipe tower (filled by plan_toolchange(...))
	std::vector<WipeTowerInfo>::iterator m_layer_info = m_plan.end();

	// This sums height of all extruded layers, not counting the layers which
	// will be later removed when the "no_sparse_layers" is used.
	float m_current_height = 0.f;

    // Stores information about used filament length per extruder:
    std::vector<float> m_used_filament_length;
    IdlePurgeCache* m_idle_cache = nullptr;
    void add_used_filament(size_t tool, float length);
    std::vector<float> idle_purge_envelope() const;
    std::vector<float> idle_layer_inputs(const std::unordered_set<int>& solid_blocks) const;

    // Return index of first toolchange that switches to non-soluble extruder
    // ot -1 if there is no such toolchange.
    int first_toolchange_to_nonsoluble(
            const std::vector<WipeTowerInfo::ToolChange>& tool_changes) const;

	void toolchange_Unload(
		WipeTowerWriterCreality &writer,
		const WipeTower::box_coordinates  &cleaning_box,
		const std::string&	 	current_material,
		const int 				new_temperature);

	void toolchange_Change(
		WipeTowerWriterCreality &writer,
        const size_t		new_tool,
		const std::string& 		new_material,
        const Vec2f&          purge_start_pos_zero,
        const Vec2f&          purge_start_pos);

	void toolchange_Wipe(
		WipeTowerWriterCreality &writer,
		const WipeTower::box_coordinates  &cleaning_box,
		float wipe_volume,
        bool round_wipe_wall);

    bool uses_pre_flush(size_t old_tool, size_t new_tool, float wipe_volume) const;
    void rebuild_pre_flush_layout(WipeTowerInfo::ToolChange& change, float height, bool first_layer);
    Vec2f pre_flush_position(const wipe_tower_pre_flush::Layout& layout,
                            const wipe_tower_pre_flush::Point& point, float origin_y) const;
    void toolchange_WipePreFlush(WipeTowerWriterCreality& writer,
                                const wipe_tower_pre_flush::Layout& layout, float origin_y);

	void get_wall_skip_points(const WipeTowerInfo& layer);
};

} // namespace Slic3r

#endif // WipeTowerCreality_
