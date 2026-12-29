#include "Model.hpp"
#include "ModelVolume.hpp"
#include "ModelInstance.hpp"
#include "Print.hpp"
#include "Layer.hpp"
#include "FDM/FlushReceiver/Program.hpp"
#include "Flow.hpp"
#include "I18N.hpp"
#include "format.hpp"
#include "SupportMergePlan.hpp"
#include "Utils.hpp"
#include "MultiDiameterModel.hpp"
#include "MixedFilament.hpp"  // 添加这行
#include "TextureMapping.hpp"
#include "VirtualFilamentResolver.hpp"
#include "TextureMappingTargetColor.hpp"

#include "libslic3r/FDM/MachineVender.hpp"
#include "libslic3r/FDM/Serialization.hpp"

#include <boost/log/trivial.hpp>
#include <algorithm>
#include <chrono>
#include <cfloat>
#include <initializer_list>
#include <numeric>
#include <unordered_set>
#include <vector>

namespace Slic3r {

// Add or remove support modifier ModelVolumes from model_object_dst to match the ModelVolumes of model_object_new
// in the exact order and with the same IDs.
// It is expected, that the model_object_dst already contains the non-support volumes of model_object_new in the correct order.
// Friend to ModelVolume to allow copying.
// static is not accepted by gcc if declared as a friend of ModelObject.
/* static */ void model_volume_list_update_supports(ModelObject &model_object_dst, const ModelObject &model_object_new)
{
    typedef std::pair<const ModelVolume*, bool> ModelVolumeWithStatus;
    std::vector<ModelVolumeWithStatus> old_volumes;
    old_volumes.reserve(model_object_dst.volumes.size());
    for (const ModelVolume *model_volume : model_object_dst.volumes)
        old_volumes.emplace_back(ModelVolumeWithStatus(model_volume, false));
    auto model_volume_lower = [](const ModelVolumeWithStatus &mv1, const ModelVolumeWithStatus &mv2){ return mv1.first->id() <  mv2.first->id(); };
    auto model_volume_equal = [](const ModelVolumeWithStatus &mv1, const ModelVolumeWithStatus &mv2){ return mv1.first->id() == mv2.first->id(); };
    std::sort(old_volumes.begin(), old_volumes.end(), model_volume_lower);
    model_object_dst.volumes.clear();
    model_object_dst.volumes.reserve(model_object_new.volumes.size());
    for (const ModelVolume *model_volume_src : model_object_new.volumes) {
        ModelVolumeWithStatus key(model_volume_src, false);
        auto it = std::lower_bound(old_volumes.begin(), old_volumes.end(), key, model_volume_lower);
        if (it != old_volumes.end() && model_volume_equal(*it, key)) {
            // The volume was found in the old list. Just copy it.
            assert(! it->second); // not consumed yet
            it->second = true;
            ModelVolume *model_volume_dst = const_cast<ModelVolume*>(it->first);
            // For support modifiers, the type may have been switched from blocker to enforcer and vice versa.
            assert((model_volume_dst->is_support_modifier() && model_volume_src->is_support_modifier()) || model_volume_dst->type() == model_volume_src->type());
            model_object_dst.volumes.emplace_back(model_volume_dst);
            if (model_volume_dst->is_support_modifier()) {
                // For support modifiers, the type may have been switched from blocker to enforcer and vice versa.
                model_volume_dst->set_type(model_volume_src->type());
                model_volume_dst->set_transformation(model_volume_src->get_transformation());
            }
            assert(model_volume_dst->get_matrix().isApprox(model_volume_src->get_matrix()));
        } else {
            // The volume was not found in the old list. Create a new copy.
            assert(model_volume_src->is_support_modifier());
            model_object_dst.volumes.emplace_back(new ModelVolume(*model_volume_src));
            model_object_dst.volumes.back()->set_model_object(&model_object_dst);
        }
    }
    // Release the non-consumed old volumes (those were deleted from the new list).
    for (ModelVolumeWithStatus &mv_with_status : old_volumes)
        if (! mv_with_status.second)
            delete mv_with_status.first;
}

static inline void model_volume_list_copy_configs(ModelObject &model_object_dst, const ModelObject &model_object_src, const ModelVolumeType type)
{
    size_t i_src, i_dst;
    for (i_src = 0, i_dst = 0; i_src < model_object_src.volumes.size() && i_dst < model_object_dst.volumes.size();) {
        const ModelVolume &mv_src = *model_object_src.volumes[i_src];
        ModelVolume       &mv_dst = *model_object_dst.volumes[i_dst];
        if (mv_src.type() != type) {
            ++ i_src;
            continue;
        }
        if (mv_dst.type() != type) {
            ++ i_dst;
            continue;
        }
        assert(mv_src.id() == mv_dst.id());
        // Copy the ModelVolume data.
        mv_dst.name   = mv_src.name;
		mv_dst.config.assign_config(mv_src.config);
        assert(mv_dst.supported_facets.id() == mv_src.supported_facets.id());
        mv_dst.supported_facets.assign(mv_src.supported_facets);
        assert(mv_dst.seam_facets.id() == mv_src.seam_facets.id());
        mv_dst.seam_facets.assign(mv_src.seam_facets);
        assert(mv_dst.mmu_segmentation_facets.id() == mv_src.mmu_segmentation_facets.id());
        mv_dst.mmu_segmentation_facets.assign(mv_src.mmu_segmentation_facets);
        assert(mv_dst.surface_color_data.id() == mv_src.surface_color_data.id());
        mv_dst.surface_color_data.assign(mv_src.surface_color_data);
        assert(mv_dst.fuzzy_skin_facets.id() == mv_src.fuzzy_skin_facets.id());
        mv_dst.fuzzy_skin_facets.assign(mv_src.fuzzy_skin_facets);
        //FIXME what to do with the materials?
        // mv_dst.m_material_id = mv_src.m_material_id;
        ++ i_src;
        ++ i_dst;
    }
}

static inline void layer_height_ranges_copy_configs(t_layer_config_ranges &lr_dst, const t_layer_config_ranges &lr_src)
{
    assert(lr_dst.size() == lr_src.size());
    auto it_src = lr_src.cbegin();
    for (auto &kvp_dst : lr_dst) {
        const auto &kvp_src = *it_src ++;
        assert(std::abs(kvp_dst.first.first  - kvp_src.first.first ) <= EPSILON);
        assert(std::abs(kvp_dst.first.second - kvp_src.first.second) <= EPSILON);
        // Layer heights are allowed do differ in case the layer height table is being overriden by the smooth profile.
        // assert(std::abs(kvp_dst.second.option("layer_height")->getFloat() - kvp_src.second.option("layer_height")->getFloat()) <= EPSILON);
        kvp_dst.second = kvp_src.second;
    }
}

static inline bool transform3d_lower(const Transform3d &lhs, const Transform3d &rhs)
{
    typedef Transform3d::Scalar T;
    const T *lv = lhs.data();
    const T *rv = rhs.data();
    for (size_t i = 0; i < 16; ++ i, ++ lv, ++ rv) {
        if (*lv < *rv)
            return true;
        else if (*lv > *rv)
            return false;
    }
    return false;
}

static inline bool transform3d_equal(const Transform3d &lhs, const Transform3d &rhs)
{
    typedef Transform3d::Scalar T;
    const T *lv = lhs.data();
    const T *rv = rhs.data();
    for (size_t i = 0; i < 16; ++ i, ++ lv, ++ rv)
        if (*lv != *rv)
            return false;
    return true;
}

struct PrintObjectTrafoAndInstances
{
    Transform3d    	trafo;
    PrintInstances	instances;
    Vec3d           trafo_offset;
    Transform3d     belt_tranfo;
    bool operator<(const PrintObjectTrafoAndInstances &rhs) const { return transform3d_lower(this->trafo, rhs.trafo); }
};

// Generate a list of trafos and XY offsets for instances of a ModelObject
static std::vector<PrintObjectTrafoAndInstances> print_objects_from_model_object(const ModelObject& model_object,
                                                                                 const Vec3d&       shrinkage_compensation)
{
    std::set<PrintObjectTrafoAndInstances> trafos;
    PrintObjectTrafoAndInstances           trafo;
    //BBS: add useful logs for debug
    int index = 0;
    for (ModelInstance *model_instance : model_object.instances) {
        if (model_instance->is_printable()) {
          //  trafo.trafo = model_instance->get_matrix();

            // Orca: Updated with XYZ filament shrinkage compensation
            Geometry::Transformation model_instance_transformation = model_instance->get_transformation();
            trafo.trafo = model_instance_transformation.get_matrix_with_applied_shrinkage_compensation(shrinkage_compensation);
            trafo.trafo_offset = model_instance_transformation.get_offset();

            auto shift = Point::new_scale(trafo.trafo.data()[12], trafo.trafo.data()[13]);
            // Reset the XY axes of the transformation.
            trafo.trafo.data()[12] = 0;
            trafo.trafo.data()[13] = 0;
            //trafo.trafo.data()[14] = 0;
            // Search or insert a trafo.
            auto it = trafos.emplace(trafo).first;
            const_cast<PrintObjectTrafoAndInstances&>(*it).instances.emplace_back(PrintInstance{ nullptr, model_instance, shift });
            //BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", Line %1%: found object %2%'s instance %3% for print")%__LINE__ %model_object.name %index;
        }
        else {
            //BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", Line %1%: found object %2%'s instance %3% not printable")%__LINE__ %model_object.name %index;
            //BOOST_LOG_TRIVIAL(debug) << boost::format(" object printable %1%, instance printable %2%, print_volume_state %3%")%model_object.printable %model_instance->printable %model_instance->print_volume_state;
        }
        index++;
    }

    //BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", Line %1%: got %2% print objects")%__LINE__ %trafos.size();
    return std::vector<PrintObjectTrafoAndInstances>(trafos.begin(), trafos.end());
}

// Compare just the layer ranges and their layer heights, not the associated configs.
// Ignore the layer heights if check_layer_heights is false.
static bool layer_height_ranges_equal(const t_layer_config_ranges &lr1, const t_layer_config_ranges &lr2, bool check_layer_height)
{
    if (lr1.size() != lr2.size())
        return false;
    auto it2 = lr2.begin();
    for (const auto &kvp1 : lr1) {
        const auto &kvp2 = *it2 ++;
        if (!kvp2.second.has("layer_height") || !kvp1.second.has("layer_height"))
            return false;
        if (std::abs(kvp1.first.first  - kvp2.first.first ) > EPSILON ||
            std::abs(kvp1.first.second - kvp2.first.second) > EPSILON ||
            (check_layer_height && std::abs(kvp1.second.option("layer_height")->getFloat() - kvp2.second.option("layer_height")->getFloat()) > EPSILON))
            return false;
    }
    return true;
}

// Returns true if va == vb when all CustomGCode items that are not ToolChangeCode are ignored.
static bool custom_per_printz_gcodes_tool_changes_differ(const std::vector<CustomGCode::Item> &va, const std::vector<CustomGCode::Item> &vb)
{
	auto it_a = va.begin();
	auto it_b = vb.begin();
	while (it_a != va.end() || it_b != vb.end()) {
		if (it_a != va.end() && it_a->type != CustomGCode::ToolChange) {
			// Skip any CustomGCode items, which are not tool changes.
			++ it_a;
			continue;
		}
		if (it_b != vb.end() && it_b->type != CustomGCode::ToolChange) {
			// Skip any CustomGCode items, which are not tool changes.
			++ it_b;
			continue;
		}
		if (it_a == va.end() || it_b == vb.end())
			// va or vb contains more Tool Changes than the other.
			return true;
		assert(it_a->type == CustomGCode::ToolChange);
		assert(it_b->type == CustomGCode::ToolChange);
		if (*it_a != *it_b)
			// The two Tool Changes differ.
			return true;
		++ it_a;
		++ it_b;
	}
	// There is no change in custom Tool Changes.
	return false;
}

DynamicPrintConfig Print::materialize_filament_retraction_config(
    const DynamicPrintConfig &full_config,
    const std::vector<int> &effective_filament_map,
    size_t logical_filament_count) const
{
    DynamicPrintConfig result;
    if (logical_filament_count == 0)
        return result;

    const auto *nozzle_diameters = full_config.option<ConfigOptionFloats>("nozzle_diameter");
    const size_t physical_nozzle_count = nozzle_diameters == nullptr || nozzle_diameters->empty()
        ? 1 : nozzle_diameters->size();

    std::vector<size_t> physical_nozzles(logical_filament_count, 0);
    for (size_t logical_tool = 0; logical_tool < logical_filament_count; ++logical_tool) {
        physical_nozzles[logical_tool] = logical_tool < physical_nozzle_count ? logical_tool : 0;
        if (logical_tool >= effective_filament_map.size() || effective_filament_map[logical_tool] <= 0)
            continue;

        const size_t mapped_nozzle = size_t(effective_filament_map[logical_tool] - 1);
        if (mapped_nozzle < physical_nozzle_count) {
            physical_nozzles[logical_tool] = mapped_nozzle;
        } else {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": mapped nozzle is out of range"
                                       << ", logical_tool=T" << logical_tool
                                       << ", mapped_nozzle=P" << (mapped_nozzle + 1)
                                       << ", physical_nozzle_count=" << physical_nozzle_count
                                       << ", fallback=P1";
        }
    }

    const auto *long_retraction_level = full_config.option<ConfigOptionInt>("enable_long_retraction_when_cut");
    const bool use_filament_long_retraction = long_retraction_level != nullptr &&
        long_retraction_level->value == LongRectrationLevel::EnableFilament;

    for (const std::string &key : print_config_def.extruder_retract_keys()) {
        const ConfigOption *printer_option = full_config.option(key);
        const auto *printer_vector = dynamic_cast<const ConfigOptionVectorBase *>(printer_option);
        if (printer_vector == nullptr || printer_vector->empty()) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": missing printer retraction vector, key=" << key;
            continue;
        }

        std::unique_ptr<ConfigOption> effective_option(printer_option->clone());
        auto *effective_vector = dynamic_cast<ConfigOptionVectorBase *>(effective_option.get());
        if (effective_vector == nullptr) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": invalid printer retraction option type, key=" << key;
            continue;
        }
        effective_vector->resize(logical_filament_count, printer_option);

        const std::string filament_key = "filament_" + key;
        const ConfigOption *filament_option = full_config.option(filament_key);
        const auto *filament_vector = dynamic_cast<const ConfigOptionVectorBase *>(filament_option);
        const bool allow_filament_override = !(
            (key == "long_retractions_when_cut" || key == "retraction_distances_when_cut") &&
            !use_filament_long_retraction);
        const bool valid_filament_override = allow_filament_override && filament_vector != nullptr &&
            filament_option->type() == printer_option->type() && !filament_vector->empty();

        if (allow_filament_override && filament_option != nullptr && !valid_filament_override) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": invalid filament retraction override, key="
                                       << filament_key;
        }

        bool warned_short_filament_vector = false;
        for (size_t logical_tool = 0; logical_tool < logical_filament_count; ++logical_tool) {
            // A legacy printer may store one shared item; ConfigOptionVector::get_at()
            // intentionally falls back to item zero when physical_nozzles is larger.
            effective_vector->set_at(printer_option, logical_tool, physical_nozzles[logical_tool]);
            // The physical row already includes the selected diameter's preset.
            // An explicit material override (including zero) always wins.
            if (!valid_filament_override)
                continue;

            size_t filament_index = logical_tool;
            if (filament_index >= filament_vector->size()) {
                filament_index = 0;
                if (filament_vector->size() > 1 && !warned_short_filament_vector) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__
                                               << ": filament retraction override is shorter than logical tools, key="
                                               << filament_key << ", override_size=" << filament_vector->size()
                                               << ", logical_filament_count=" << logical_filament_count
                                               << ", fallback=T0";
                    warned_short_filament_vector = true;
                }
            }
            if (!filament_vector->is_nil(filament_index))
                effective_vector->set_at(filament_option, logical_tool, filament_index);
        }

        result.set_key_value(key, effective_option.release());
    }

    return result;
}

// Short project arrays inherit the first anchor on all remaining plates.
// Compare the same values that tower generation and bed validation consume.
static bool tower_coordinate_changed(const ConfigOption* before, const ConfigOption* after, int plate_index)
{
    const auto* old_values = dynamic_cast<const ConfigOptionFloats*>(before);
    const auto* new_values = dynamic_cast<const ConfigOptionFloats*>(after);
    if (!old_values || !new_values || old_values->empty() || new_values->empty() || plate_index < 0)
        return true;
    return old_values->get_at(plate_index) != new_values->get_at(plate_index);
}

// Collect changes to print config, account for overrides of extruder retract values by filament presets.
//BBS: add plate index
static t_config_option_keys print_config_diffs(
    const PrintConfig        &current_config,
    const DynamicPrintConfig &new_full_config,
    const DynamicPrintConfig &effective_retraction_config,
    int plate_index)
{
    t_config_option_keys print_diff;
    for (const t_config_option_key &opt_key : current_config.keys()) {
        const ConfigOption *opt_old = current_config.option(opt_key);
        assert(opt_old != nullptr);
        const ConfigOption *opt_new = effective_retraction_config.option(opt_key);
        if (opt_new == nullptr)
            opt_new = new_full_config.option(opt_key);
        // assert(opt_new != nullptr);
        if (opt_new == nullptr)
            //FIXME This may happen when executing some test cases.
            continue;
        if (*opt_new != *opt_old) {
            // Print::resolve_filament_mapping() may append runtime-only mixed
            // filament proxies to m_config.filament_map. Compare the physical
            // prefix so this transient tail does not invalidate an unchanged
            // project on the next apply().
            if (opt_key == "filament_map") {
                const auto *old_map = dynamic_cast<const ConfigOptionInts *>(opt_old);
                const auto *new_map = dynamic_cast<const ConfigOptionInts *>(opt_new);
                const auto *filament_diameters =
                    new_full_config.option<ConfigOptionFloats>("filament_diameter");
                const size_t physical_count = filament_diameters == nullptr ? 0 : filament_diameters->size();
                if (old_map != nullptr && new_map != nullptr && new_map->values.size() == physical_count &&
                    old_map->values.size() >= physical_count &&
                    std::equal(new_map->values.begin(), new_map->values.end(), old_map->values.begin()))
                    continue;
            }

            if ((opt_key != "wipe_tower_x" && opt_key != "wipe_tower_y") ||
                tower_coordinate_changed(opt_old, opt_new, plate_index))
                print_diff.emplace_back(opt_key);
        }
    }

    return print_diff;
}

// Prepare for storing of the full print config into new_full_config to be exported into the G-code and to be used by the PlaceholderParser.
//BBS: add plate index
static t_config_option_keys full_print_config_diffs(const DynamicPrintConfig &current_full_config, const DynamicPrintConfig &new_full_config, int plate_index)
{
    t_config_option_keys full_config_diff;
    for (const t_config_option_key &opt_key : new_full_config.keys()) {
        const ConfigOption *opt_old = current_full_config.option(opt_key);
        const ConfigOption *opt_new = new_full_config.option(opt_key);
        if (opt_old == nullptr || *opt_new != *opt_old) {
            if ((opt_key != "wipe_tower_x" && opt_key != "wipe_tower_y") ||
                tower_coordinate_changed(opt_old, opt_new, plate_index))
                full_config_diff.emplace_back(opt_key);
        }
    }
    return full_config_diff;
}

// Repository for solving partial overlaps of ModelObject::layer_config_ranges.
// Here the const DynamicPrintConfig* point to the config in ModelObject::layer_config_ranges.
class LayerRanges
{
public:
    struct LayerRange {
        t_layer_height_range        layer_height_range;
        // Config is owned by the associated ModelObject.
        const DynamicPrintConfig*   config { nullptr };

        bool operator<(const LayerRange &rhs) const throw() { return this->layer_height_range < rhs.layer_height_range; }
    };

    LayerRanges() = default;
    LayerRanges(const t_layer_config_ranges &in) { this->assign(in); }

    // Convert input config ranges into continuous non-overlapping sorted vector of intervals and their configs.
    void assign(const t_layer_config_ranges &in) {
        m_ranges.clear();
        m_ranges.reserve(in.size());
        // Input ranges are sorted lexicographically. First range trims the other ranges.
        coordf_t last_z = 0;
        for (const std::pair<const t_layer_height_range, ModelConfig> &range : in)
            if (range.first.second > last_z) {
                coordf_t min_z = std::max(range.first.first, 0.);
                if (min_z > last_z + EPSILON) {
                    m_ranges.push_back({ t_layer_height_range(last_z, min_z) });
                    last_z = min_z;
                }
                if (range.first.second > last_z + EPSILON) {
                    const DynamicPrintConfig *cfg = &range.second.get();
                    m_ranges.push_back({ t_layer_height_range(last_z, range.first.second), cfg });
                    last_z = range.first.second;
                }
            }
        if (m_ranges.empty())
            m_ranges.push_back({ t_layer_height_range(0, DBL_MAX) });
        else if (m_ranges.back().config == nullptr)
            m_ranges.back().layer_height_range.second = DBL_MAX;
        else
            m_ranges.push_back({ t_layer_height_range(m_ranges.back().layer_height_range.second, DBL_MAX) });
    }

    const DynamicPrintConfig* config(const t_layer_height_range &range) const {
        auto it = std::lower_bound(m_ranges.begin(), m_ranges.end(), LayerRange{ { range.first - EPSILON, range.second - EPSILON } });
        // #ys_FIXME_COLOR
        // assert(it != m_ranges.end());
        // assert(it == m_ranges.end() || std::abs(it->first.first  - range.first ) < EPSILON);
        // assert(it == m_ranges.end() || std::abs(it->first.second - range.second) < EPSILON);
        if (it == m_ranges.end() ||
            std::abs(it->layer_height_range.first - range.first) > EPSILON ||
            std::abs(it->layer_height_range.second - range.second) > EPSILON )
            return nullptr; // desired range doesn't found
        return it == m_ranges.end() ? nullptr : it->config;
    }

    std::vector<LayerRange>::const_iterator begin() const { return m_ranges.cbegin(); }
    std::vector<LayerRange>::const_iterator end  () const { return m_ranges.cend(); }
    size_t                                  size () const { return m_ranges.size(); }

private:
    // Layer ranges with their config overrides and list of volumes with their snug bounding boxes in a given layer range.
    std::vector<LayerRange>  m_ranges;
};

// To track Model / ModelObject updates between the front end and back end, including layer height ranges, their configs,
// and snug bounding boxes of ModelVolumes.
struct ModelObjectStatus {
    enum Status {
        Unknown,
        Old,
        New,
        Moved,
        Deleted,
    };

    enum class PrintObjectRegionsStatus {
        Invalid,
        Valid,
        PartiallyValid,
    };

    ModelObjectStatus(ObjectID id, Status status = Unknown) : id(id), status(status) {}
    ~ModelObjectStatus() { if (print_object_regions) print_object_regions->ref_cnt_dec(); }

    // Key of the set.
    ObjectID                                    id;
    // Status of this ModelObject with id on apply().
    Status                                      status;
    // PrintObjects to be generated for this ModelObject including their base transformation.
    std::vector<PrintObjectTrafoAndInstances>   print_instances;
    // Regions shared by the associated PrintObjects.
    PrintObjectRegions                         *print_object_regions { nullptr };
    // Status of the above.
    PrintObjectRegionsStatus                    print_object_regions_status { PrintObjectRegionsStatus::Invalid };

    // Search by id.
    bool operator<(const ModelObjectStatus &rhs) const { return id < rhs.id; }
};

struct ModelObjectStatusDB
{
    void add(const ModelObject &model_object, const ModelObjectStatus::Status status) {
        assert(db.find(ModelObjectStatus(model_object.id())) == db.end());
        db.emplace(model_object.id(), status);
    }

    bool add_if_new(const ModelObject &model_object, const ModelObjectStatus::Status status) {
        auto it = db.find(ModelObjectStatus(model_object.id()));
        if (it == db.end()) {
            db.emplace_hint(it, model_object.id(), status);
            return true;
        }
        return false;
    }

    const ModelObjectStatus& get(const ModelObject &model_object) {
        auto it = db.find(ModelObjectStatus(model_object.id()));
        assert(it != db.end());
        return *it;
    }

    const ModelObjectStatus& reuse(const ModelObject &model_object) {
        const ModelObjectStatus &result = this->get(model_object);
        assert(result.status != ModelObjectStatus::Deleted);
        return result;
    }

    std::set<ModelObjectStatus> db;
};

struct PrintObjectStatus {
    enum Status {
        Unknown,
        Deleted,
        Reused,
        New
    };

    PrintObjectStatus(PrintObject *print_object, Status status = Unknown) :
        id(print_object->model_object()->id()),
        print_object(print_object),
        trafo(print_object->trafo()),
        /*belt_offset(print_object->belt_offset()),*/
        status(status) {}
    PrintObjectStatus(ObjectID id) : id(id), print_object(nullptr), trafo(Transform3d::Identity()), status(Unknown) {}

    // ID of the ModelObject & PrintObject
    ObjectID         id;
    // Pointer to the old PrintObject
    PrintObject     *print_object;
    // Trafo generated with model_object->world_matrix(true)
    Transform3d      trafo;
    //Vec3d            belt_offset;
    Status           status;

    // Search by id.
    bool operator<(const PrintObjectStatus &rhs) const { return id < rhs.id; }
};

class PrintObjectStatusDB {
public:
    using iterator          = std::multiset<PrintObjectStatus>::iterator;
    using const_iterator    = std::multiset<PrintObjectStatus>::const_iterator;

    PrintObjectStatusDB(const PrintObjectPtrs &print_objects) {
        for (PrintObject *print_object : print_objects)
            m_db.emplace(PrintObjectStatus(print_object));
    }

    struct iterator_range : std::pair<const_iterator, const_iterator>
    {
        using std::pair<const_iterator, const_iterator>::pair;
        iterator_range(const std::pair<const_iterator, const_iterator> in) : std::pair<const_iterator, const_iterator>(in) {}

        const_iterator begin() throw() { return this->first; }
        const_iterator end() throw() { return this->second; }
    };

    iterator_range get_range(const ModelObject &model_object) const {
        return m_db.equal_range(PrintObjectStatus(model_object.id()));
    }

    iterator_range get_range(const ModelObjectStatus &model_object_status) const {
        return m_db.equal_range(PrintObjectStatus(model_object_status.id));
    }

    size_t count(const ModelObject &model_object) {
        return m_db.count(PrintObjectStatus(model_object.id()));
    }

    std::multiset<PrintObjectStatus>::iterator begin() { return m_db.begin(); }
    std::multiset<PrintObjectStatus>::iterator end()   { return m_db.end(); }

    void clear() {
        m_db.clear();
    }

private:
    std::multiset<PrintObjectStatus> m_db;
};

static inline bool model_volume_solid_or_modifier(const ModelVolume &mv)
{
    ModelVolumeType type = mv.type();
    return type == ModelVolumeType::MODEL_PART || type == ModelVolumeType::NEGATIVE_VOLUME || type == ModelVolumeType::PARAMETER_MODIFIER;
}

static inline Transform3f trafo_for_bbox(const Transform3d &object_trafo, const Transform3d &volume_trafo)
{
    Transform3d m = object_trafo * volume_trafo;
    m.translation().x() = 0.;
    m.translation().y() = 0.;
    return m.cast<float>();
}

static inline bool trafos_differ_in_rotation_by_z_and_mirroring_by_xy_only(const Transform3d &t1, const Transform3d &t2)
{
    if (std::abs(t1.translation().z() - t2.translation().z()) > EPSILON)
        // One of the object is higher than the other above the build plate (or below the build plate).
        return false;
    Matrix3d m1 = t1.matrix().block<3, 3>(0, 0);
    Matrix3d m2 = t2.matrix().block<3, 3>(0, 0);
    Matrix3d m = m2.inverse() * m1;
    Vec3d    z = m.block<3, 1>(0, 2);
    if (std::abs(z.x()) > EPSILON || std::abs(z.y()) > EPSILON || std::abs(z.z() - 1.) > EPSILON)
        // Z direction or length changed.
        return false;
    // Z still points in the same direction and it has the same length.
    Vec3d    x = m.block<3, 1>(0, 0);
    Vec3d    y = m.block<3, 1>(0, 1);
    if (std::abs(x.z()) > EPSILON || std::abs(y.z()) > EPSILON)
        return false;
    double   lx2 = x.squaredNorm();
    double   ly2 = y.squaredNorm();
    if (lx2 - 1. > EPSILON * EPSILON || ly2 - 1. > EPSILON * EPSILON)
        return false;
    // Verify whether the vectors x, y are still perpendicular.
    double   d   = x.dot(y);
    return std::abs(d * d) < EPSILON * lx2 * ly2;
}

static PrintObjectRegions::BoundingBox transformed_its_bbox2d(const indexed_triangle_set &its, const Transform3f &m, float offset)
{
    assert(! its.indices.empty());

    PrintObjectRegions::BoundingBox bbox(m * its.vertices[its.indices.front()(0)]);
    for (const stl_triangle_vertex_indices &tri : its.indices)
        for (int i = 0; i < 3; ++ i)
            bbox.extend(m * its.vertices[tri(i)]);
    bbox.min() -= Vec3f(offset, offset, float(EPSILON));
    bbox.max() += Vec3f(offset, offset, float(EPSILON));
    return bbox;
}

static void transformed_its_bboxes_in_z_ranges(
    const indexed_triangle_set                                    &its,
    const Transform3f                                             &m,
    const std::vector<t_layer_height_range>                       &z_ranges,
    std::vector<std::pair<PrintObjectRegions::BoundingBox, bool>> &bboxes,
    const float                                                    offset)
{
    bboxes.assign(z_ranges.size(), std::make_pair(PrintObjectRegions::BoundingBox(), false));
    for (const stl_triangle_vertex_indices &tri : its.indices) {
        const Vec3f pts[3] = { m * its.vertices[tri(0)], m * its.vertices[tri(1)], m * its.vertices[tri(2)] };
        for (size_t irange = 0; irange < z_ranges.size(); ++ irange) {
            const t_layer_height_range                       &z_range = z_ranges[irange];
            std::pair<PrintObjectRegions::BoundingBox, bool> &bbox    = bboxes[irange];
            auto bbox_extend = [&bbox](const Vec3f& p) {
                if (bbox.second) {
                    bbox.first.extend(p);
                } else {
                    bbox.first.min() = bbox.first.max() = p;
                    bbox.second = true;
                }
            };
            int iprev = 2;
            for (int iedge = 0; iedge < 3; ++ iedge) {
                const Vec3f *p1 = &pts[iprev];
                const Vec3f *p2 = &pts[iedge];
                // Sort the edge points by Z.
                if (p1->z() > p2->z())
                    std::swap(p1, p2);
                if (p2->z() <= z_range.first || p1->z() >= z_range.second) {
                    // Out of this slab.
                } else if (p1->z() < z_range.first) {
                    if (p2->z() > z_range.second) {
                        // Two intersections.
                        float zspan = p2->z() - p1->z();
                        float t1 = (z_range.first - p1->z())  / zspan;
                        float t2 = (z_range.second - p1->z()) / zspan;
                        Vec2f p = to_2d(*p1);
                        Vec2f v(p2->x() - p1->x(), p2->y() - p1->y());
                        bbox_extend(to_3d((p + v * t1).eval(), float(z_range.first)));
                        bbox_extend(to_3d((p + v * t2).eval(), float(z_range.second)));
                    } else {
                        // Single intersection with the lower limit.
                        float t = (z_range.first - p1->z()) / (p2->z() - p1->z());
                        Vec2f v(p2->x() - p1->x(), p2->y() - p1->y());
                        bbox_extend(to_3d((to_2d(*p1) + v * t).eval(), float(z_range.first)));
                        bbox_extend(*p2);
                    }
                } else if (p2->z() > z_range.second) {
                    // Single intersection with the upper limit.
                    float t = (z_range.second - p1->z()) / (p2->z() - p1->z());
                    Vec2f v(p2->x() - p1->x(), p2->y() - p1->y());
                    bbox_extend(to_3d((to_2d(*p1) + v * t).eval(), float(z_range.second)));
                    bbox_extend(*p1);
                } else {
                    // Both points are inside.
                    bbox_extend(*p1);
                    bbox_extend(*p2);
                }
                iprev = iedge;
            }
        }
    }

    for (std::pair<PrintObjectRegions::BoundingBox, bool> &bbox : bboxes) {
        bbox.first.min() -= Vec3f(offset, offset, float(EPSILON));
        bbox.first.max() += Vec3f(offset, offset, float(EPSILON));
    }
}

// Last PrintObject for this print_object_regions has been fully invalidated (deleted).
// Keep print_object_regions, but delete those volumes, which were either removed from new_volumes, or which rotated or scaled, so they need
// their bounding boxes to be recalculated.
void print_objects_regions_invalidate_keep_some_volumes(PrintObjectRegions &print_object_regions, ModelVolumePtrs old_volumes, ModelVolumePtrs new_volumes)
{
    print_object_regions.all_regions.clear();

    model_volumes_sort_by_id(old_volumes);
    model_volumes_sort_by_id(new_volumes);

    size_t i_cached_volume      = 0;
    size_t last_cached_volume   = 0;
    size_t i_old                = 0;
    for (size_t i_new = 0; i_new < new_volumes.size(); ++ i_new)
        if (model_volume_solid_or_modifier(*new_volumes[i_new])) {
            for (; i_old < old_volumes.size(); ++ i_old)
                if (old_volumes[i_old]->id() >= new_volumes[i_new]->id())
                    break;
            if (i_old != old_volumes.size() && old_volumes[i_old]->id() == new_volumes[i_new]->id()) {
                if (old_volumes[i_old]->get_matrix().isApprox(new_volumes[i_new]->get_matrix())) {
                    // Reuse the volume.
                    for (; print_object_regions.cached_volume_ids[i_cached_volume] < old_volumes[i_old]->id(); ++ i_cached_volume)
                        assert(i_cached_volume < print_object_regions.cached_volume_ids.size());
                    assert(i_cached_volume < print_object_regions.cached_volume_ids.size() && print_object_regions.cached_volume_ids[i_cached_volume] == old_volumes[i_old]->id());
                    print_object_regions.cached_volume_ids[last_cached_volume ++] = print_object_regions.cached_volume_ids[i_cached_volume ++];
                } else {
                    // Don't reuse the volume.
                }
            }
        }
    print_object_regions.cached_volume_ids.erase(print_object_regions.cached_volume_ids.begin() + last_cached_volume, print_object_regions.cached_volume_ids.end());
}

// Find a bounding box of a volume's part intersecting layer_range. Such a bounding box will likely be smaller in XY than the full bounding box,
// thus it will intersect with lower number of other volumes.
const PrintObjectRegions::BoundingBox* find_volume_extents(const PrintObjectRegions::LayerRangeRegions &layer_range, const ModelVolume &volume)
{
    auto it = lower_bound_by_predicate(layer_range.volumes.begin(), layer_range.volumes.end(), [&volume](const PrintObjectRegions::VolumeExtents &l){ return l.volume_id < volume.id(); });
    return it != layer_range.volumes.end() && it->volume_id == volume.id() ? &it->bbox : nullptr;
}

// Find a bounding box of a topmost printable volume referenced by this modifier given this_region_id.
PrintObjectRegions::BoundingBox find_modifier_volume_extents(const PrintObjectRegions::LayerRangeRegions &layer_range, const int this_region_id)
{
    // Find the top-most printable volume of this modifier, or the printable volume itself.
    const PrintObjectRegions::VolumeRegion &this_region = layer_range.volume_regions[this_region_id];
    const PrintObjectRegions::BoundingBox *this_extents = find_volume_extents(layer_range, *this_region.model_volume);
    assert(this_extents);
    PrintObjectRegions::BoundingBox out { *this_extents };
    if (! this_region.model_volume->is_model_part())
        for (int parent_region_id = this_region.parent;;) {
            assert(parent_region_id >= 0);
            const PrintObjectRegions::VolumeRegion &parent_region  = layer_range.volume_regions[parent_region_id];
            const PrintObjectRegions::BoundingBox  *parent_extents = find_volume_extents(layer_range, *parent_region.model_volume);
            assert(parent_extents);
            out.extend(*parent_extents);
            if (parent_region.model_volume->is_model_part())
                break;
            parent_region_id = parent_region.parent;
        }
    return out;
}

PrintRegionConfig region_config_from_model_volume(
    const PrintRegionConfig &default_or_parent_region_config,
    const DynamicPrintConfig *layer_range_config, const ModelVolume &volume,
    size_t num_extruders, const std::vector<int> &process_variant_source_indices,
    int ignored_legacy_wall_filament, const DynamicPrintConfig *process_variant_context);

// Texture Mapping virtual IDs describe a sidewall treatment, not executable
// tools for infill. Invalid generic assignments must fail closed instead of
// being silently rewritten to a physical component.
static PrintRegionConfig normalize_texture_mapping_region_config(
    PrintRegionConfig                  config,
    const TextureMappingManager       &texture_mapping,
    const ModelObject                 *model_object = nullptr)
{
    const TextureMappingZone *wall_zone = config.wall_filament.value > 0 ?
        texture_mapping.zone_from_runtime_id(static_cast<unsigned int>(config.wall_filament.value)) : nullptr;
    const TextureMappingZone *sparse_zone = config.sparse_infill_filament.value > 0 ?
        texture_mapping.zone_from_runtime_id(static_cast<unsigned int>(config.sparse_infill_filament.value)) : nullptr;
    const TextureMappingZone *solid_zone = config.solid_infill_filament.value > 0 ?
        texture_mapping.zone_from_runtime_id(static_cast<unsigned int>(config.solid_infill_filament.value)) : nullptr;

    if (sparse_zone != nullptr || solid_zone != nullptr)
        throw SlicingError("Texture Mapping zones may be assigned only to sidewalls, not directly to infill roles.");
    if (model_object != nullptr) {
        if (const TextureMappingZone *bound = active_texture_mapping_object_zone(*model_object, texture_mapping)) {
            if (!bound->ready_for_assignment() || bound->component_ids.empty() ||
                !bound->zone_id_1based)
                throw SlicingError("An object references a disabled or broken Texture Mapping binding.");
            config.wall_filament.value = static_cast<int>(*bound->zone_id_1based);
            // Generic material and MMU paint identify target colors. The object
            // palette owns all executable body tools, including the fill substrate.
            config.sparse_infill_filament.value = static_cast<int>(bound->component_ids.front());
            config.solid_infill_filament.value = static_cast<int>(bound->component_ids.front());
            return config;
        }
    }
    if (wall_zone == nullptr)
        return config;
    if (!wall_zone->ready_for_assignment() || wall_zone->component_ids.empty())
        throw SlicingError("A sidewall references a disabled or broken Texture Mapping zone.");
    return config;
}

// Preserve semantic color overrides before normalizing bound execution roles.
// Ordinary parts keep their source-volume base; ranges and modifiers supply a
// regional base without replacing the bound recipe's executable tools.
static unsigned int texture_mapping_region_base_override(
    const ModelVolume &volume, const DynamicPrintConfig *layer_range_config,
    unsigned int inherited, const TextureMappingManager &texture_mapping)
{
    if (active_texture_mapping_object_zone(*volume.get_object(), texture_mapping) == nullptr)
        return 0;
    const bool independent_binding =
        texture_mapping_object_binding_stable_id(
            volume.get_object()->config).has_value();
    unsigned int result = volume.is_model_part() ? 0 : inherited;
    const auto apply = [&result, independent_binding](
                           const DynamicPrintConfig &config) {
        if (const ConfigOption *option = config.option("extruder");
            option != nullptr && option->getInt() > 0)
            result = static_cast<unsigned int>(option->getInt());
        if (independent_binding)
            if (const ConfigOption *option =
                    config.option("wall_filament");
                option != nullptr && option->getInt() > 0)
                result = static_cast<unsigned int>(option->getInt());
    };
    if (volume.is_modifier()) {
        apply(volume.config.get());
        if (!volume.material_id().empty())
            if (const ModelMaterial *material = volume.material())
                apply(material->config.get());
    }
    if (volume.is_model_part() && layer_range_config != nullptr)
        apply(*layer_range_config);
    return result;
}

static PrintRegionConfig painted_region_config(
    const PrintRegionConfig          &parent,
    unsigned int                      painted_extruder_id,
    const TextureMappingManager      &texture_mapping,
    bool                              object_bound)
{
    PrintRegionConfig config = parent;
    if (object_bound) {
        // The original MMU facet ID remains in PaintedRegion / ModelVolume for
        // target sampling. It must never replace the bound wall recipe or become
        // a legacy FullSpectrum execution tool.
        return normalize_texture_mapping_region_config(std::move(config), texture_mapping);
    }
    if (texture_mapping.zone_from_runtime_id(painted_extruder_id) != nullptr) {
        // Texture-painted facets alter the wall only. Preserve the parent
        // sparse/solid material so no virtual Texture ID reaches infill.
        config.wall_filament.value = static_cast<int>(painted_extruder_id);
        return normalize_texture_mapping_region_config(std::move(config), texture_mapping);
    }

    // Preserve the established FullSpectrum / MMU painting behavior byte for
    // byte in semantics: roles following the old wall follow the new paint.
    const int  parent_wall = config.wall_filament.value;
    const bool keep_sparse = config.sparse_infill_filament.value != parent_wall;
    const bool keep_solid  = config.solid_infill_filament.value != parent_wall;
    config.wall_filament.value = static_cast<int>(painted_extruder_id);
    if (!keep_sparse) config.sparse_infill_filament.value = config.wall_filament.value;
    if (!keep_solid)  config.solid_infill_filament.value  = config.wall_filament.value;
    return config;
}

static PrintRegionConfig region_config_from_painted_filament(
    const PrintObjectRegions::LayerRangeRegions    &layer_range,
    int                                            parent_region_id,
    unsigned int                                   painted_filament_id,
    const MixedFilamentManager                    &mixed_filaments,
    size_t                                         num_physical_filaments,
    const TextureMappingManager                   &texture_mapping)
{
    const PrintObjectRegions::VolumeRegion &parent = layer_range.volume_regions[parent_region_id];
    const bool object_bound =
        active_texture_mapping_object_zone(*parent.model_volume->get_object(), texture_mapping) != nullptr;
    if (object_bound || texture_mapping.zone_from_runtime_id(painted_filament_id) != nullptr)
        return painted_region_config(parent.region->config(), painted_filament_id, texture_mapping, object_bound);

    PrintRegionConfig cfg = parent.region->config();
    const MixedFilament *mixed = mixed_filaments.mixed_filament_from_id(painted_filament_id, num_physical_filaments);
    const size_t total_filaments = mixed_filaments.total_filaments(num_physical_filaments);
    const bool has_inner_wall_recipe = mixed != nullptr && mixed->is_available(num_physical_filaments) &&
        std::any_of(mixed->inner_wall_filaments.begin(), mixed->inner_wall_filaments.end(),
                    [total_filaments](unsigned int id) { return id >= 1 && id <= total_filaments; });

    // A painted two-wall recipe owns both its inner walls and the fill they enclose.
    // Keep the logical recipe ID so slicing can resolve every inner wall and its mixed helpers.
    // Ordinary painting continues to inherit independent fill assignments.
    const int parent_wall_filament = cfg.wall_filament.value;
    if (has_inner_wall_recipe || cfg.sparse_infill_filament.value == parent_wall_filament)
        cfg.sparse_infill_filament.value = painted_filament_id;
    if (has_inner_wall_recipe || cfg.solid_infill_filament.value == parent_wall_filament)
        cfg.solid_infill_filament.value = painted_filament_id;
    cfg.wall_filament.value = painted_filament_id;
    return cfg;
}

void print_region_ref_inc(PrintRegion &r) { ++ r.m_ref_cnt; }
void print_region_ref_reset(PrintRegion &r) { r.m_ref_cnt = 0; }
int  print_region_ref_cnt(const PrintRegion &r) { return r.m_ref_cnt; }

// Verify whether the PrintRegions of a PrintObject are still valid, possibly after updating the region configs.
// Before region configs are updated, callback_invalidate() is called to possibly stop background processing.
// Returns false if this object needs to be resliced because regions were merged or split.
bool verify_update_print_object_regions(
    ModelVolumePtrs                     model_volumes,
    const PrintRegionConfig            &default_region_config,
    size_t                              num_extruders,
    const std::vector<unsigned int>    &painting_extruders,
    const MixedFilamentManager        &mixed_filaments,
    size_t                              num_physical_filaments,
    const TextureMappingManager        &texture_mapping,
    PrintObjectRegions                 &print_object_regions,
    const std::function<void(const PrintRegionConfig&, const PrintRegionConfig&, const t_config_option_keys&)> &callback_invalidate,
    const std::vector<int>             &process_variant_source_indices,
    const DynamicPrintConfig          *process_variant_context)
{
    // Sort by ModelVolume ID.
    model_volumes_sort_by_id(model_volumes);

    for (std::unique_ptr<PrintRegion> &region : print_object_regions.all_regions)
        print_region_ref_reset(*region);

    // Verify and / or update PrintRegions produced by ModelVolumes, layer range modifiers, modifier volumes.
    for (PrintObjectRegions::LayerRangeRegions &layer_range : print_object_regions.layer_ranges) {
        // Each modifier ModelVolume intersecting this layer_range shall be referenced here at least once if it intersects some
        // printable ModelVolume at this layer_range even if it does not modify its overlapping printable ModelVolume configuration yet.
        // VolumeRegions reference ModelVolumes in layer_range.volume_regions the order they are stored in ModelObject volumes.
        // Remember whether a given modifier ModelVolume was visited already.
        auto it_model_volume_modifier_last = model_volumes.end();
        for (PrintObjectRegions::VolumeRegion &region : layer_range.volume_regions)
            if (region.model_volume->is_model_part() || region.model_volume->is_modifier()) {
                auto it_model_volume = lower_bound_by_predicate(model_volumes.begin(), model_volumes.end(), [&region](const ModelVolume *l){ return l->id() < region.model_volume->id(); });
                assert(it_model_volume != model_volumes.end() && (*it_model_volume)->id() == region.model_volume->id());
                const int ignored_legacy_wall =
                    inactive_legacy_texture_mapping_wall(*(*it_model_volume)->get_object(), texture_mapping);
                if (region.model_volume->is_modifier() && it_model_volume != it_model_volume_modifier_last) {
                    // A modifier ModelVolume is visited for the first time.
                    // A visited modifier may not have had parent volume_regions created overlapping with some model parts or modifiers,
                    // if the visited modifier did not modify their properties. Now the visited modifier's configuration may have changed,
                    // which may require new regions to be created.
                    it_model_volume_modifier_last = it_model_volume;
                    int next_region_id = int(&region - layer_range.volume_regions.data());
                    const PrintObjectRegions::BoundingBox *bbox = find_volume_extents(layer_range, *region.model_volume);
                    assert(bbox);
                    for (int parent_region_id = next_region_id - 1; parent_region_id >= 0; -- parent_region_id) {
                        const PrintObjectRegions::VolumeRegion &parent_region = layer_range.volume_regions[parent_region_id];
                        assert(parent_region.model_volume != region.model_volume);
                        if (parent_region.model_volume->is_model_part() || parent_region.model_volume->is_modifier()) {
                            // volume_regions are produced in decreasing order of parent volume_regions ids.
                            // Some regions may not have been generated the last time by generate_print_object_regions().
                            assert(next_region_id == int(layer_range.volume_regions.size()) ||
                                   layer_range.volume_regions[next_region_id].model_volume != region.model_volume ||
                                   layer_range.volume_regions[next_region_id].parent <= parent_region_id);
                            if (next_region_id < int(layer_range.volume_regions.size()) &&
                                layer_range.volume_regions[next_region_id].model_volume == region.model_volume &&
                                layer_range.volume_regions[next_region_id].parent == parent_region_id) {
                                // A parent region is already overridden.
                                ++ next_region_id;
                            } else if (PrintObjectRegions::BoundingBox parent_bbox = find_modifier_volume_extents(layer_range, parent_region_id); parent_bbox.intersects(*bbox))
                                // Such parent region does not exist. If it is needed, then we need to reslice.
                                // Only create new region for a modifier, which actually modifies config of it's parent.
                                if (PrintRegionConfig config = normalize_texture_mapping_region_config(
                                        region_config_from_model_volume(parent_region.region->config(), nullptr, **it_model_volume, num_extruders, process_variant_source_indices, ignored_legacy_wall, process_variant_context),
                                        texture_mapping, (*it_model_volume)->get_object());
                                    config != parent_region.region->config() ||
                                    texture_mapping_region_base_override(**it_model_volume, nullptr,
                                        parent_region.region->texture_mapping_base_override(), texture_mapping) !=
                                        parent_region.region->texture_mapping_base_override())
                                    // This modifier newly overrides a region, which it did not before. We need to reslice.
                                    return false;
                        }
                    }
                }
                PrintRegionConfig cfg = normalize_texture_mapping_region_config(
                    region.parent == -1 ?
                        region_config_from_model_volume(default_region_config, layer_range.config, **it_model_volume, num_extruders, process_variant_source_indices, ignored_legacy_wall, process_variant_context) :
                        region_config_from_model_volume(layer_range.volume_regions[region.parent].region->config(), nullptr, **it_model_volume, num_extruders, process_variant_source_indices, ignored_legacy_wall, process_variant_context),
                    texture_mapping, (*it_model_volume)->get_object());
                const unsigned int target_base = texture_mapping_region_base_override(**it_model_volume,
                    region.parent == -1 ? layer_range.config : nullptr,
                    region.parent == -1 ? 0 : layer_range.volume_regions[region.parent].region->texture_mapping_base_override(),
                    texture_mapping);
                // A semantic-only edit must rebuild the clipped regions and both
                // Texture Mapping modes, even when all executable roles match.
                if (target_base != region.region->texture_mapping_base_override())
                    return false;
                if (cfg != region.region->config()) {
                    // Region configuration changed.
                    if (print_region_ref_cnt(*region.region) == 0) {
                        // Region is referenced for the first time. Just change its parameters.
                        // Stop the background process before assigning new configuration to the regions.
                        t_config_option_keys diff = region.region->config().diff(cfg);
                        callback_invalidate(region.region->config(), cfg, diff);
                        region.region->config_apply_only(cfg, diff, false);
                        if (std::find(diff.begin(), diff.end(), "wall_loops") != diff.end()) {
                            // diff contains "wall_loops"
                            return false;
                        }

                    } else 
                    {
                        // Region is referenced multiple times, thus the region is being split. We need to reslice.
                        return false;
                    }
                }
                print_region_ref_inc(*region.region);
            }
    }

    // Verify and / or update PrintRegions produced by color painting.
    for (const PrintObjectRegions::LayerRangeRegions &layer_range : print_object_regions.layer_ranges)
        for (const PrintObjectRegions::PaintedRegion &region : layer_range.painted_regions) {
            const PrintObjectRegions::VolumeRegion &parent_region = layer_range.volume_regions[region.parent];
            PrintRegionConfig cfg = region_config_from_painted_filament(
                layer_range, region.parent, region.extruder_id,
                mixed_filaments, num_physical_filaments, texture_mapping);
            if (parent_region.region->texture_mapping_base_override() != region.region->texture_mapping_base_override())
                return false;
            if (cfg != region.region->config()) {
                // Region configuration changed.
                if (print_region_ref_cnt(*region.region) == 0) {
                    // Region is referenced for the first time. Just change its parameters.
                    // Stop the background process before assigning new configuration to the regions.
                    t_config_option_keys diff = region.region->config().diff(cfg);
                    callback_invalidate(region.region->config(), cfg, diff);
                    region.region->config_apply_only(cfg, diff, false);
                } else {
                    // Region is referenced multiple times, thus the region is being split. We need to reslice.
                    return false;
                }
            }
            print_region_ref_inc(*region.region);
        }

    // Verify and / or update PrintRegions produced by fuzzy skin painting.
    for (const PrintObjectRegions::LayerRangeRegions &layer_range : print_object_regions.layer_ranges) {
        for (const PrintObjectRegions::FuzzySkinPaintedRegion &region : layer_range.fuzzy_skin_painted_regions) {
            const PrintRegion &parent_print_region = *region.parent_print_object_region(layer_range);
            PrintRegionConfig  cfg                 = parent_print_region.config();
            cfg.fuzzy_skin.value                   = FuzzySkinType::All;
            if (parent_print_region.texture_mapping_base_override() != region.region->texture_mapping_base_override())
                return false;
            if (cfg != region.region->config()) {
                // Region configuration changed.
                if (print_region_ref_cnt(*region.region) == 0) {
                    // Region is referenced for the first time. Just change its parameters.
                    // Stop the background process before assigning new configuration to the regions.
                    t_config_option_keys diff = region.region->config().diff(cfg);
                    callback_invalidate(region.region->config(), cfg, diff);
                    region.region->config_apply_only(cfg, diff, false);
                } else {
                    // Region is referenced multiple times, thus the region is being split. We need to reslice.
                    return false;
                }
            }
            print_region_ref_inc(*region.region);
        }
    }

    // Lastly verify, whether some regions were not merged.
    {
        std::vector<const PrintRegion*> regions;
        regions.reserve(print_object_regions.all_regions.size());
        for (std::unique_ptr<PrintRegion> &region : print_object_regions.all_regions) {
            assert(print_region_ref_cnt(*region) > 0);
            regions.emplace_back(&(*region.get()));
        }
        std::sort(regions.begin(), regions.end(), [](const PrintRegion *l, const PrintRegion *r){ return l->identity_hash() < r->identity_hash(); });
        for (size_t i = 0; i < regions.size(); ++ i) {
            size_t hash = regions[i]->identity_hash();
            size_t j = i;
            for (++ j; j < regions.size() && regions[j]->identity_hash() == hash; ++ j)
                if (*regions[i] == *regions[j]) {
                    // Regions were merged. We need to reslice.
                    return false;
                }
        }
    }

    return true;
}

// Update caches of volume bounding boxes.
void update_volume_bboxes(
    std::vector<PrintObjectRegions::LayerRangeRegions>  &layer_ranges,
    std::vector<ObjectID>                               &cached_volume_ids,
    ModelVolumePtrs                                      model_volumes,
    const Transform3d                                   &object_trafo,
    const float                                          offset)
{
    // output will be sorted by the order of model_volumes sorted by their ObjectIDs.
    model_volumes_sort_by_id(model_volumes);

    if (layer_ranges.size() == 1) {
        PrintObjectRegions::LayerRangeRegions &layer_range = layer_ranges.front();
        std::vector<PrintObjectRegions::VolumeExtents> volumes_old(std::move(layer_range.volumes));
        layer_range.volumes.reserve(model_volumes.size());
        for (const ModelVolume *model_volume : model_volumes)
            if (model_volume_solid_or_modifier(*model_volume)) {
                if (std::binary_search(cached_volume_ids.begin(), cached_volume_ids.end(), model_volume->id())) {
                    auto it = lower_bound_by_predicate(volumes_old.begin(), volumes_old.end(), [model_volume](PrintObjectRegions::VolumeExtents &l) { return l.volume_id < model_volume->id(); });
                    if (it != volumes_old.end() && it->volume_id == model_volume->id())
                        layer_range.volumes.emplace_back(*it);
                } else
                    if(model_volume->get_convex_hull().empty())
                    {
                        // Convex hull is empty when mesh.facets_count() <= 1 (set in ModelVolume constructor).
                        // In this case mesh.its.indices is also empty, so skip to avoid null-deref crash
                        // in transformed_its_bbox2d(). This volume will be re-evaluated on the next
                        // background-process update once the mesh is fully initialized.
                        if (!model_volume->mesh().its.indices.empty())
                            layer_range.volumes.push_back({model_volume->id(), transformed_its_bbox2d(model_volume->mesh().its,
                                                              trafo_for_bbox(object_trafo, model_volume->get_matrix()), offset)});
                    }else{
                        layer_range.volumes.push_back({model_volume->id(), transformed_its_bbox2d(model_volume->get_convex_hull().its,
                                                          trafo_for_bbox(object_trafo, model_volume->get_matrix()), offset)});
                    }
                    

            }
    } else {
        std::vector<std::vector<PrintObjectRegions::VolumeExtents>> volumes_old;
        if (cached_volume_ids.empty())
            for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges)
                layer_range.volumes.clear();
        else {
            volumes_old.reserve(layer_ranges.size());
            for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges)
                volumes_old.emplace_back(std::move(layer_range.volumes));
        }

        std::vector<std::pair<PrintObjectRegions::BoundingBox, bool>> bboxes;
        std::vector<t_layer_height_range>                             ranges;
        ranges.reserve(layer_ranges.size());
        for (const PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges) {
            t_layer_height_range r = layer_range.layer_height_range;
            r.first  -= EPSILON;
            r.second += EPSILON;
            ranges.emplace_back(r);
        }
        for (const ModelVolume *model_volume : model_volumes)
            if (model_volume_solid_or_modifier(*model_volume)) {
                if (std::binary_search(cached_volume_ids.begin(), cached_volume_ids.end(), model_volume->id())) {
                    for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges) {
                        const auto &vold = volumes_old[&layer_range - layer_ranges.data()];
                        auto it = lower_bound_by_predicate(vold.begin(), vold.end(), [model_volume](const PrintObjectRegions::VolumeExtents &l) { return l.volume_id < model_volume->id(); });
                        if (it != vold.end() && it->volume_id == model_volume->id())
                            layer_range.volumes.emplace_back(*it);
                    }
                } else {
                    transformed_its_bboxes_in_z_ranges(model_volume->mesh().its, trafo_for_bbox(object_trafo, model_volume->get_matrix()), ranges, bboxes, offset);
                    for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges)
                        if (auto &bbox = bboxes[&layer_range - layer_ranges.data()]; bbox.second)
                            layer_range.volumes.push_back({ model_volume->id(), bbox.first });
                }
            }
    }

    cached_volume_ids.clear();
    cached_volume_ids.reserve(model_volumes.size());
    for (const ModelVolume *v : model_volumes)
        if (model_volume_solid_or_modifier(*v))
            cached_volume_ids.emplace_back(v->id());
}

// Either a fresh PrintObject, or PrintObject regions were invalidated (merged, split).
// Generate PrintRegions from scratch.
static PrintObjectRegions* generate_print_object_regions(
    PrintObjectRegions                          *print_object_regions_old,
    const ModelVolumePtrs                       &model_volumes,
    const LayerRanges                           &model_layer_ranges,
    const PrintRegionConfig                     &default_region_config,
    const Transform3d                           &trafo,
    size_t                                       num_extruders,
    const float                                  xy_contour_compensation,
    const std::vector<unsigned int>             & painting_extruders,
    const MixedFilamentManager                  &mixed_filaments,
    size_t                                       num_physical_filaments,
    const TextureMappingManager                 & texture_mapping,
    const std::vector<int>                      &process_variant_source_indices,
    const DynamicPrintConfig                   *process_variant_context,
    const bool                                   has_painted_fuzzy_skin)
{
    // Reuse the old object or generate a new one.
    auto out = print_object_regions_old ? std::unique_ptr<PrintObjectRegions>(print_object_regions_old) : std::make_unique<PrintObjectRegions>();
    auto &all_regions          = out->all_regions;
    auto &layer_ranges_regions = out->layer_ranges;

    all_regions.clear();

    bool reuse_old = print_object_regions_old && !print_object_regions_old->layer_ranges.empty();

    if (reuse_old) {
        // Reuse old bounding boxes of some ModelVolumes and their ranges.
        // Verify that the old ranges match the new ranges.
        assert(model_layer_ranges.size() == layer_ranges_regions.size());
        for (const auto &range : model_layer_ranges) {
            PrintObjectRegions::LayerRangeRegions &r = layer_ranges_regions[&range - &*model_layer_ranges.begin()];
            assert(range.layer_height_range == r.layer_height_range);
            // If model::assign_copy() is called, layer_ranges_regions is copied thus the pointers to configs are lost.
            r.config = range.config;
            r.volume_regions.clear();
            r.painted_regions.clear();
            r.fuzzy_skin_painted_regions.clear();
        }
    } else {
        out->trafo_bboxes = trafo;
        layer_ranges_regions.reserve(model_layer_ranges.size());
        for (const auto &range : model_layer_ranges)
            layer_ranges_regions.push_back({ range.layer_height_range, range.config });
    }

    const bool is_mm_painted = num_extruders > 1 && std::any_of(model_volumes.cbegin(), model_volumes.cend(), [](const ModelVolume *mv) { return mv->is_mm_painted(); });
    update_volume_bboxes(layer_ranges_regions, out->cached_volume_ids, model_volumes, out->trafo_bboxes, is_mm_painted ? 0.f : std::max(0.f, xy_contour_compensation));

    std::vector<PrintRegion*> region_set;
    auto get_create_region = [&region_set, &all_regions](PrintRegionConfig &&config, unsigned int target_base = 0) -> PrintRegion* {
        const size_t config_hash = config.hash();
        const size_t hash = PrintRegion::identity_hash(config_hash, target_base);
        auto it = Slic3r::lower_bound_by_predicate(region_set.begin(), region_set.end(), [&config, hash, target_base](const PrintRegion* l) {
            return l->identity_hash() < hash || (l->identity_hash() == hash &&
                (l->config() < config || (l->config() == config && l->texture_mapping_base_override() < target_base))); });
        if (it != region_set.end() && (*it)->identity_hash() == hash &&
            (*it)->texture_mapping_base_override() == target_base && (*it)->config() == config)
            return *it;
        // Insert into a sorted array, it has O(n) complexity, but the calling algorithm has an O(n^2*log(n)) complexity anyways.
        all_regions.emplace_back(std::make_unique<PrintRegion>(std::move(config), config_hash, int(all_regions.size()), target_base));
        PrintRegion *region = all_regions.back().get();
        region_set.emplace(it, region);
        return region;
    };

    // Chain the regions in the order they are stored in the volumes list.
    for (int volume_id = 0; volume_id < int(model_volumes.size()); ++ volume_id) {
        const ModelVolume &volume = *model_volumes[volume_id];
        if (model_volume_solid_or_modifier(volume)) {
            const int ignored_legacy_wall =
                inactive_legacy_texture_mapping_wall(*volume.get_object(), texture_mapping);
            for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges_regions)
                if (const PrintObjectRegions::BoundingBox *bbox = find_volume_extents(layer_range, volume); bbox) {
                    if (volume.is_model_part()) {
                        // Add a model volume, assign an existing region or generate a new one.
                        layer_range.volume_regions.push_back({
                            &volume, -1,
                            get_create_region(normalize_texture_mapping_region_config(
                                region_config_from_model_volume(default_region_config, layer_range.config, volume, num_extruders, process_variant_source_indices, ignored_legacy_wall, process_variant_context),
                                texture_mapping, volume.get_object()),
                                texture_mapping_region_base_override(volume, layer_range.config, 0, texture_mapping)),
                            bbox
                        });
                    } else if (volume.is_negative_volume()) {
                        // Add a negative (subtractor) volume. Such volume has neither region nor parent volume assigned.
                        layer_range.volume_regions.push_back({ &volume, -1, nullptr, bbox });
                    } else {
                        assert(volume.is_modifier());
                        // Modifiers may be chained one over the other. Check for overlap, merge DynamicPrintConfigs.
                        bool added = false;
                        int  parent_model_part_id = -1;
                        for (int parent_region_id = int(layer_range.volume_regions.size()) - 1; parent_region_id >= 0; -- parent_region_id) {
                            const PrintObjectRegions::VolumeRegion &parent_region = layer_range.volume_regions[parent_region_id];
                            const ModelVolume                      &parent_volume = *parent_region.model_volume;
                            if (parent_volume.is_model_part() || parent_volume.is_modifier())
                                if (PrintObjectRegions::BoundingBox parent_bbox = find_modifier_volume_extents(layer_range, parent_region_id); parent_bbox.intersects(*bbox)) {
                                    // Only create new region for a modifier, which actually modifies config of it's parent.
                                    if (PrintRegionConfig config = normalize_texture_mapping_region_config(
                                            region_config_from_model_volume(parent_region.region->config(), nullptr, volume, num_extruders, process_variant_source_indices, ignored_legacy_wall, process_variant_context),
                                            texture_mapping, volume.get_object());
                                        config != parent_region.region->config() ||
                                        texture_mapping_region_base_override(volume, nullptr,
                                            parent_region.region->texture_mapping_base_override(), texture_mapping) !=
                                            parent_region.region->texture_mapping_base_override()) {
                                        added = true;
                                        layer_range.volume_regions.push_back({ &volume, parent_region_id,
                                            get_create_region(std::move(config), texture_mapping_region_base_override(volume, nullptr,
                                                parent_region.region->texture_mapping_base_override(), texture_mapping)), bbox });
                                    } else if (parent_model_part_id == -1 && parent_volume.is_model_part())
                                        parent_model_part_id = parent_region_id;
                                }
                        }
                        if (! added && parent_model_part_id >= 0)
                            // This modifier does not override any printable volume's configuration, however it may in the future.
                            // Store it so that verify_update_print_object_regions() will handle this modifier correctly if its configuration changes.
                            layer_range.volume_regions.push_back({ &volume, parent_model_part_id, layer_range.volume_regions[parent_model_part_id].region, bbox });
                    }
                }
            }
    }

    // add painting regions.
    for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges_regions) {
        for (unsigned int painted_extruder_id : painting_extruders)
            for (int parent_region_id = 0; parent_region_id < int(layer_range.volume_regions.size()); ++ parent_region_id)
                if (const PrintObjectRegions::VolumeRegion &parent_region = layer_range.volume_regions[parent_region_id];
                    parent_region.model_volume->is_model_part() || parent_region.model_volume->is_modifier()) {
                    PrintRegionConfig cfg = region_config_from_painted_filament(
                        layer_range, parent_region_id, painted_extruder_id,
                        mixed_filaments, num_physical_filaments, texture_mapping);
                    layer_range.painted_regions.push_back({ painted_extruder_id, parent_region_id,
                        get_create_region(std::move(cfg), parent_region.region->texture_mapping_base_override())});
                }
        // Sort the regions by parent region::print_object_region_id() and extruder_id to help the slicing algorithm when applying MMU segmentation.
        std::sort(layer_range.painted_regions.begin(), layer_range.painted_regions.end(), [&layer_range](auto &l, auto &r) {
            int lid = layer_range.volume_regions[l.parent].region->print_object_region_id();
            int rid = layer_range.volume_regions[r.parent].region->print_object_region_id();
            return lid < rid || (lid == rid && l.extruder_id < r.extruder_id); });
    }

    // Finally add fuzzy skin regions
    if (has_painted_fuzzy_skin) {
        using FuzzySkinParentType = PrintObjectRegions::FuzzySkinPaintedRegion::ParentType;

        for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges_regions) {
            // FuzzySkinPaintedRegion can override different parts of the Layer than PaintedRegions,
            // so FuzzySkinPaintedRegion has to point to both VolumeRegion and PaintedRegion.
            for (int parent_volume_region_id = 0; parent_volume_region_id < int(layer_range.volume_regions.size()); ++parent_volume_region_id) {
                if (const PrintObjectRegions::VolumeRegion &parent_volume_region = layer_range.volume_regions[parent_volume_region_id]; parent_volume_region.model_volume->is_model_part() || parent_volume_region.model_volume->is_modifier()) {
                    PrintRegionConfig cfg = parent_volume_region.region->config();
                    cfg.fuzzy_skin.value  = FuzzySkinType::All;
                    layer_range.fuzzy_skin_painted_regions.push_back({FuzzySkinParentType::VolumeRegion, parent_volume_region_id,
                        get_create_region(std::move(cfg), parent_volume_region.region->texture_mapping_base_override())});
                }
            }

            for (int parent_painted_regions_id = 0; parent_painted_regions_id < int(layer_range.painted_regions.size()); ++parent_painted_regions_id) {
                const PrintObjectRegions::PaintedRegion &parent_painted_region = layer_range.painted_regions[parent_painted_regions_id];

                PrintRegionConfig cfg = parent_painted_region.region->config();
                cfg.fuzzy_skin.value  = FuzzySkinType::All;
                layer_range.fuzzy_skin_painted_regions.push_back({FuzzySkinParentType::PaintedRegion, parent_painted_regions_id,
                    get_create_region(std::move(cfg), parent_painted_region.region->texture_mapping_base_override())});
            }

            // Sort the regions by parent region::print_object_region_id() to help the slicing algorithm when applying fuzzy skin segmentation.
            std::sort(layer_range.fuzzy_skin_painted_regions.begin(), layer_range.fuzzy_skin_painted_regions.end(), [&layer_range](auto &l, auto &r) {
                return l.parent_print_object_region_id(layer_range) < r.parent_print_object_region_id(layer_range);
            });
        }
    }

    return out.release();
}

bool detect_auto_temperature(const Slic3r::DynamicPrintConfig& config, const Slic3r::Print* print)
{
    const Slic3r::ConfigOptionBools* _config1 = config.option<Slic3r::ConfigOptionBools>("material_flow_dependent_temperature");
    bool                            material_flow_dependent_temperature = _config1 == nullptr ? false : _config1->get_at(0);
    // bool material_flow_dependent_temperature = config.option<Slic3r::ConfigOptionBool>("material_flow_dependent_temperature")->getBool();
    if (print && material_flow_dependent_temperature && print->getMultiColor()) {
        BOOST_LOG_TRIVIAL(error) << "Multi color slicing has turned off automatic temperature";
    }
    return false;
}

bool detect_creality_os(const Slic3r::DynamicPrintConfig& config)
{
    int                               cnt     = 0;
    const Slic3r::ConfigOptionString* _config = config.option<Slic3r::ConfigOptionString>("printer_model");
    if (_config) {
        std::string printer_model = _config->serialize();
        if (boost::contains(printer_model.c_str(), "K1C")
            || boost::contains(printer_model.c_str(), "K2 Plus")
            || boost::contains(printer_model.c_str(), "K1 Max")
            || boost::contains(printer_model.c_str(), "K1")
            || boost::contains(printer_model.c_str(), "F008")) 
        {
            return true;
        }
    }
    return false;
}

bool detect_multi_color_slice(const Slic3r::DynamicPrintConfig& config, const Slic3r::Model& model)
{
    int                                cnt      = 0;
    const Slic3r::ConfigOptionStrings* _config2 = config.option<Slic3r::ConfigOptionStrings>("default_filament_colour");
    std::vector<std::string>           values   = _config2 == nullptr ? std::vector<std::string>() : _config2->vserialize();
    for (auto& value : values) {
        if (!value.empty()) {
            cnt++;
        }
    }
    if (cnt > 1) {
        return true;
    }

    if (model.plates_custom_gcodes.size() > 0) {
        const Slic3r::CustomGCode::Info& info = model.plates_custom_gcodes.begin()->second;
        int                              cnt  = 0;
        for (const Slic3r::CustomGCode::Item& item : info.gcodes)
            if (item.type == Slic3r::CustomGCode::ColorChange || item.type == Slic3r::CustomGCode::ToolChange)
                ++cnt;
        if (cnt > 0)
            return true;
    }
    return false;
}

bool detect_creality_cfs(const Slic3r::DynamicPrintConfig& config)
{
    return creality::is_firmwaresoft_mm_printer_from_string(config.opt_string("printer_model"));
}
size_t count_used_physical_extruders(const std::vector<unsigned int> &used_extruders_1based,
                                      const MixedFilamentManager    &mixed_mgr,
                                      const TextureMappingManager   &texture_mgr,
                                      size_t                         num_physical)
{
    std::unordered_set<unsigned int> physical_extruders;
    for (unsigned int filament_id : used_extruders_1based) {
        if (filament_id >= 1 && filament_id <= num_physical) {
            physical_extruders.insert(filament_id);
            continue;
        }
        if (mixed_mgr.is_mixed(filament_id, num_physical)) {
            const std::vector<unsigned int> components =
                mixed_mgr.expand_filament_usage({filament_id}, num_physical).physical_filament_ids;
            physical_extruders.insert(components.begin(), components.end());
            continue;
        }
        if (const TextureMappingZone *zone = texture_mgr.zone_from_runtime_id(filament_id);
            zone != nullptr && zone->ready_for_assignment()) {
            for (const unsigned int component_id : zone->component_ids)
                if (component_id >= 1 && component_id <= num_physical)
                    physical_extruders.insert(component_id);
        }
    }
    return physical_extruders.size();
}

static void normalize_automatic_filament_mapping(DynamicPrintConfig &config,
                                                 unsigned int max_used_physical)
{
    const ConfigOptionEnum<FilamentMapMode> *mode =
        config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", false);
    if (mode == nullptr || mode->value != fmmAutoForSaving)
        return;

    // Mapping-capable printers already have a project-prepared physical map.
    // Preserve it: resolve_filament_mapping() validates that map before adding
    // runtime-only proxies for mixed filaments. Rebuilding it here would both
    // replace the selected nozzles and append virtual slots to the project map.
    const auto *supports_mapping = config.option<ConfigOptionBool>("support_filament_nozzle_mapping", false);
    if (supports_mapping != nullptr && supports_mapping->value)
        return;

    auto strings_size = [&config](const char *key) {
        const ConfigOptionStrings *option = config.option<ConfigOptionStrings>(key, false);
        return option != nullptr ? option->values.size() : size_t(0);
    };

    const ConfigOptionInts *saved_map = config.option<ConfigOptionInts>("filament_map", false);
    FilamentMapAutoInput input;
    input.filament_count = std::max({
        strings_size("filament_settings_id"),
        strings_size("filament_type"),
        strings_size("filament_colour"),
        saved_map != nullptr ? saved_map->values.size() : size_t(0)
    });
    input.filament_count = std::max(input.filament_count, size_t(max_used_physical));
    const ConfigOptionFloats *nozzles = config.option<ConfigOptionFloats>("nozzle_diameter", false);
    input.nozzle_count = nozzles != nullptr ? nozzles->values.size() : size_t(0);
    if (input.filament_count == 0 || input.nozzle_count == 0)
        return;

    std::string error;
    const std::vector<int> effective_map = resolve_effective_filament_map(
        fmmAutoForSaving,
        saved_map != nullptr ? saved_map->values : std::vector<int>(),
        input,
        &error);
    if (!error.empty())
        return;

    config.option<ConfigOptionInts>("filament_map", true)->values = effective_map;
    config.option<ConfigOptionInts>("filament_map_2", true)->values = build_filament_map_2(effective_map);
    config.option<ConfigOptionInts>("filament_volume_map", true)->values.assign(effective_map.size(), 0);
}

std::vector<unsigned int> get_used_extruders(const Model &model, DynamicPrintConfig new_full_config,
                                             int curr_plate_index, bool include_custom_gcode = true)
{
    std::vector<unsigned int> plate_extruders;
    const auto *diameters = new_full_config.option<ConfigOptionFloats>("filament_diameter");
    const size_t num_physical = diameters != nullptr ? diameters->values.size() : 0;
    const auto *colors_option = new_full_config.option<ConfigOptionStrings>("filament_colour");
    std::vector<std::string> colors = colors_option != nullptr ? colors_option->values : std::vector<std::string>{};
    colors.resize(num_physical, "#26A69A");
    MixedFilamentManager mixed_snapshot;
    mixed_snapshot.load_custom_entries(new_full_config.has("mixed_filament_definitions") ?
        new_full_config.opt_string("mixed_filament_definitions") : std::string(), colors);
    TextureMappingManager texture_snapshot;
    texture_snapshot.load_definitions(new_full_config.has("texture_mapping_definitions") ?
        new_full_config.opt_string("texture_mapping_definitions") : std::string(),
        texture_mapping_id_context(num_physical, mixed_snapshot));

	int glb_support_intf_extr = new_full_config.opt_int("support_interface_filament");
	int glb_support_extr = new_full_config.opt_int("support_filament");
    const bool glb_support = new_full_config.opt_bool("enable_support");
    const bool glb_raft = new_full_config.opt_int("raft_layers") > 0;
    const bool glb_enforced_support = new_full_config.opt_int("enforce_support_layers") > 0;

	for (int obj_idx = 0; obj_idx < model.objects.size(); obj_idx++) {

		ModelObject* mo =  model.objects[obj_idx];
        for(auto  ins : mo->instances)
        {
            if (!ins->is_printable())
                continue;
            const std::vector<unsigned int> body_extruders =
                collect_object_body_runtime_filaments(*mo, new_full_config, texture_snapshot);
            plate_extruders.insert(plate_extruders.end(), body_extruders.begin(), body_extruders.end());
            // Support, raft and enforced layers inherit independently, including explicit zero overrides.
            const ConfigOption *obj_support_opt = mo->config.option("enable_support");
            const ConfigOption *obj_raft_opt = mo->config.option("raft_layers");
            const ConfigOption *obj_enforced_support_opt = mo->config.option("enforce_support_layers");
            const bool obj_support = (obj_support_opt != nullptr ? obj_support_opt->getBool() : glb_support) ||
                                     (obj_raft_opt != nullptr ? obj_raft_opt->getInt() > 0 : glb_raft) ||
                                     (obj_enforced_support_opt != nullptr ?
                                          obj_enforced_support_opt->getInt() > 0 : glb_enforced_support);
            if (!obj_support)
                continue;

            // An explicit zero selects the object's body tools, not the global
            // fixed support filament. Only a missing object option inherits.
            const ConfigOption *support_intf_extr_opt = mo->config.option("support_interface_filament");
            const int obj_support_intf_extr = support_intf_extr_opt != nullptr ?
                support_intf_extr_opt->getInt() : glb_support_intf_extr;
            if (obj_support_intf_extr != 0)
                plate_extruders.push_back(obj_support_intf_extr);

            const ConfigOption *support_extr_opt = mo->config.option("support_filament");
            const int obj_support_extr = support_extr_opt != nullptr ?
                support_extr_opt->getInt() : glb_support_extr;
            if (obj_support_extr != 0)
                plate_extruders.push_back(obj_support_extr);
        }
        
	}
       
    if (include_custom_gcode) {
        //BBS
        // Mixed filament IDs can exceed the physical filament count.
        // Do not filter them out here; downstream functions (e.g.
        // count_used_physical_extruders) resolve mixed IDs correctly.
        if (const ConfigOptionStrings *color_option = new_full_config.option<ConfigOptionStrings>("filament_colour")) {
			if (model.plates_custom_gcodes.find(curr_plate_index) != model.plates_custom_gcodes.end()) {
				for (const CustomGCode::Item &item : model.plates_custom_gcodes.at(curr_plate_index).gcodes) {
					if ((item.type == CustomGCode::Type::ToolChange ||
                         item.type == CustomGCode::Type::ColorChange) && item.extruder > 0)
						plate_extruders.push_back(unsigned(item.extruder));
				}
			}
		}
	}
	std::sort(plate_extruders.begin(), plate_extruders.end());
	auto it_end = std::unique(plate_extruders.begin(), plate_extruders.end());
	plate_extruders.resize(std::distance(plate_extruders.begin(), it_end));
	return plate_extruders;

}


//Transform3d beltXForm(const Transform3d& offset, float angle) 
//{
//    float theta = angle * PI / 180.0f;
//
//    Transform3d xf0 = offset;
//
//    Transform3d xf1             = Transform3d::Identity();
//    xf1(2, 2)           = 1.0f / sinf(theta);
//    xf1(1, 2)           = -1.0f / tanf(theta);
//
//    Transform3d xf2     = Transform3d::Identity();
//    xf2(2, 2)           = 0.0f;
//    xf2(1, 1)           = 0.0f;
//    xf2(2, 1)           = -1.0f;
//    xf2(1, 2)           = 1.0f;
//
//    Vec3d                    xf3Data(0.0f, 0.0f, 0.0f);
//    Geometry::Transformation _trans;
//    _trans.set_offset(xf3Data);
//    auto xf3 = _trans.get_offset_matrix();
//
//    Transform3d xf =xf3 * xf2 * xf1 * xf0;
//    return xf;
//}



// Use the actual Print objects, not all printable objects in the incoming
// project: the latter may include instances belonging to another plate.
static std::optional<std::string> texture_mapping_print_dependency_signature(const Print &print)
{
    const TextureMappingManager &manager = print.texture_mapping_manager();
    std::vector<uint64_t> used_zone_ids;
    for (const PrintObject *object : print.objects()) {
        if (object == nullptr)
            return std::nullopt;
        const auto object_zone_ids = texture_mapping_used_zone_ids(*object, manager);
        if (!object_zone_ids)
            return std::nullopt;
        used_zone_ids.insert(used_zone_ids.end(), object_zone_ids->begin(), object_zone_ids->end());
    }
    return manager.slicing_dependency_signature(used_zone_ids);
}

[[noreturn]] static void throw_missing_filament(unsigned int filament_id, const std::string &location = {})
{
    if (!location.empty())
        BOOST_LOG_TRIVIAL(error) << "Invalid filament assignment " << filament_id << " at " << location;
    throw SlicingError(Slic3r::format(_u8L("Filament %1% was not found. Please select another filament before slicing."), filament_id));
}

Print::ApplyStatus Print::apply(const Model &model, DynamicPrintConfig new_full_config)
{
    require_nozzle_type_runtime_ready(new_full_config);
    const bool type_based_runtime = has_nozzle_type_parameters(new_full_config);
    DynamicPrintConfig process_variant_context;
    if (type_based_runtime) {
        if (const ConfigOption* types = new_full_config.option("print_nozzle_types"))
            process_variant_context.set_key_value("print_nozzle_types", types->clone());
        const auto* variants = process_variant_context.option<ConfigOptionStrings>("print_nozzle_types");
        const auto* nozzles = new_full_config.option<ConfigOptionFloats>("nozzle_diameter");
        if (variants == nullptr || nozzles == nullptr || variants->empty() || variants->size() != nozzles->size())
            throw ConfigurationError("Incomplete runtime process nozzle identities");
        const auto validate_local = [&process_variant_context](const DynamicPrintConfig& local) {
            for (const auto& key : local.keys())
                if (print_options_with_variant.count(key) != 0 && !is_process_variant_selector(key))
                    local_process_parameter_value_index(local, process_variant_context, key, 0);
        };
        for (const ModelObject* object : model.objects) {
            validate_local(object->config.get());
            for (const ModelVolume* volume : object->volumes)
                validate_local(volume->config.get());
            for (const auto& range : object->layer_config_ranges)
                validate_local(range.second.get());
        }
        for (const auto& material : model.materials)
            validate_local(material.second->config.get());
    }
    std::vector<int> process_variant_source_indices;
    if (const auto* indices = new_full_config.option<ConfigOptionInts>("process_variant_source_indices")) {
        // Global source-row positions have no meaning for a sparse shared local table.
        if (process_variant_context.empty())
            process_variant_source_indices = indices->values;
        new_full_config.erase("process_variant_source_indices");
        const auto* nozzles = new_full_config.option<ConfigOptionFloats>("nozzle_diameter");
        const size_t physical_nozzle_count = nozzles == nullptr ? 0 : nozzles->size();
        const bool invalid_mapping = !process_variant_source_indices.empty() &&
            (process_variant_source_indices.size() != physical_nozzle_count ||
             std::any_of(process_variant_source_indices.begin(), process_variant_source_indices.end(),
                         [](int index) { return index < 0; }));
        if (invalid_mapping) {
            if (type_based_runtime)
                throw ConfigurationError("Invalid runtime process type mapping");
            BOOST_LOG_TRIVIAL(error) << "Invalid Process variant source mapping: mapping_size="
                                     << process_variant_source_indices.size()
                                     << ", physical_nozzle_count=" << physical_nozzle_count
                                     << "; falling back to identity rows";
            process_variant_source_indices.resize(physical_nozzle_count);
            std::iota(process_variant_source_indices.begin(), process_variant_source_indices.end(), 0);
        }
    }

    // Creality:for appearance shortage
    // Mutual exclusion (config-level): don't allow both algorithms to be enabled at the same time.
    // - max_volumetric_extrusion_rate_slope != 0 => disable msao_recovery_enable
    // - msao_recovery_enable == true => force max_volumetric_extrusion_rate_slope to 0
    if (auto* slope_opt = new_full_config.option<ConfigOptionFloat>("max_volumetric_extrusion_rate_slope", false); slope_opt != nullptr) {
        if (auto* ms_opt = new_full_config.option<ConfigOptionBool>("msao_recovery_enable", false); ms_opt != nullptr) {
            if (slope_opt->value != 0.0)
                ms_opt->value = false;
            else if (ms_opt->value)
                slope_opt->value = 0.0;
        }
    }

    // Applying a preset runs several times before the first frame. Keep the
    // full diagnostic dump available at debug/trace level without serializing
    // and writing every option during normal startup and editing.
    if (get_logging_level() >= 4) {
        const auto file = boost::filesystem::path(temporary_dir()) / "full_print_config.json";
        new_full_config.save_to_json(file.string(), "", "", "");
    }

#if _DEBUG
    ConfigOptionFloats *wipe_x_option = dynamic_cast<ConfigOptionFloats *>(new_full_config.option("wipe_tower_x"));
    ConfigOptionFloats *wipe_y_option = dynamic_cast<ConfigOptionFloats *>(new_full_config.option("wipe_tower_y"));

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" wipe_tower_x : %1%.")%wipe_x_option->get_at(0);
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" wipe_tower_y : %1%.")%wipe_y_option->get_at(0);
#endif

#ifdef _DEBUG
    check_model_ids_validity(model);
#endif /* _DEBUG */
    this->setCrealityOS(detect_creality_os(new_full_config));
    this->setMultiColor(detect_multi_color_slice(new_full_config, model));
    this->setCrealityCFS(detect_creality_cfs(new_full_config));
    detect_auto_temperature(new_full_config, this);

    ConfigOptionStrings* strings_opt = new_full_config.option<ConfigOptionStrings>("filament_colour");
    ConfigOptionStrings* strings_type = new_full_config.option<ConfigOptionStrings>("filament_type");
    std::string default_filament_colour, default_filament_type;
    if(strings_opt->values.size() > 0) {
        size_t used_filaments = strings_opt->values.size();
        std::vector<std::string> default_colors(used_filaments);
        std::vector<std::string> default_types(used_filaments);
        const auto used_extruders_color_started_at = std::chrono::steady_clock::now();
        std::vector<unsigned int> used_extruders =  get_used_extruders(model, new_full_config, this->m_plate_index);
        BOOST_LOG_TRIVIAL(warning) << "[SLICE_PREFLIGHT_TIMING] stage=USED_EXTRUDERS_COLOR_SETUP elapsed_ms="
                                   << std::chrono::duration<double, std::milli>(
                                          std::chrono::steady_clock::now() - used_extruders_color_started_at)
                                          .count();
        for(unsigned i : used_extruders) {
            int extruder = i -1;
            if(extruder >= used_filaments)
                continue;
                
            default_colors[extruder] = strings_opt->values[extruder];
            default_types[extruder] = strings_type->values[extruder];
        }

        for(size_t i = 0; i < used_filaments; i++) {
            default_filament_colour += default_colors[i];
            default_filament_type += default_types[i];
            if(i != used_filaments - 1) {
                default_filament_colour += ";";
                default_filament_type += ";";
            }
        }
    }
    ConfigOptionStrings* dfc = new_full_config.option<ConfigOptionStrings>("default_filament_colour", true);
    ConfigOptionStrings* dft = new_full_config.option<ConfigOptionStrings>("default_filament_type", true);  
    if (dfc) {
        dfc->deserialize(default_filament_colour);
    }
    if(dft) {
        dft->deserialize(default_filament_type);
    }

    //BBS: add more logs
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", Line %1%: enter")%__LINE__;
    // Normalize the config.
	new_full_config.option("print_settings_id",            true);
	new_full_config.option("filament_settings_id",         true);
	new_full_config.option("printer_settings_id",          true);
    // Ensure newly introduced mixed filament keys are present so in-session updates are detected.
    new_full_config.option("dithering_z_step_size", true);
    new_full_config.option("dithering_local_z_mode", true);
    new_full_config.option("dithering_step_painted_zones_only", true);
    new_full_config.option("mixed_color_layer_height_a", true);
    new_full_config.option("mixed_color_layer_height_b", true);
    new_full_config.option("mixed_filament_gradient_mode", true);
    new_full_config.option("mixed_filament_height_lower_bound", true);
    new_full_config.option("mixed_filament_height_upper_bound", true);
    new_full_config.option("mixed_filament_advanced_dithering", true);
    new_full_config.option("mixed_filament_pointillism_pixel_size", true);
    new_full_config.option("mixed_filament_pointillism_line_gap", true);
    new_full_config.option("mixed_filament_surface_indentation", true);
    new_full_config.option("mixed_filament_definitions", true);
    new_full_config.option("enable_mixed_color_sublayer", true);
    new_full_config.option("mixed_color_min_sublayer_height", true);
    new_full_config.option("texture_mapping_definitions", true);
    new_full_config.option("texture_mapping_global_settings", true);
    // NOTE: enable_mixed_color_sublayer is NOT a member of PrintConfig / PrintObjectConfig
    // (it's only registered dynamically via the config definition system), so we cannot
    // register it on m_config / m_default_object_config here. Instead, the diff for this
    // key is handled manually further below in Print::apply().
    // Validate the incoming virtual filament namespace without replacing the
    // managers still used by the current config/objects during invalidation.
    MixedFilamentManager next_mixed_filaments = mixed_filament_manager();
    TextureMappingManager next_texture_mapping;
    size_t num_physical = 0;
    {
        int   mixed_gradient_mode   = 0;
        float mixed_height_lower    = 0.04f;
        float mixed_height_upper    = 0.16f;
        bool  mixed_advanced_dither = false;
        std::string mixed_custom_definitions;
        if (new_full_config.has("mixed_filament_gradient_mode")) {
            if (const ConfigOptionBool *opt = new_full_config.option<ConfigOptionBool>("mixed_filament_gradient_mode"))
                mixed_gradient_mode = opt->value ? 1 : 0;
        }
        if (new_full_config.has("mixed_filament_height_lower_bound"))
            mixed_height_lower = float(new_full_config.opt_float("mixed_filament_height_lower_bound"));
        if (new_full_config.has("mixed_filament_height_upper_bound"))
            mixed_height_upper = float(new_full_config.opt_float("mixed_filament_height_upper_bound"));
        if (new_full_config.has("mixed_filament_advanced_dithering")) {
            if (const ConfigOptionBool *opt = new_full_config.option<ConfigOptionBool>("mixed_filament_advanced_dithering"))
                mixed_advanced_dither = opt->value;
        }
        if (new_full_config.has("mixed_filament_definitions"))
            mixed_custom_definitions = new_full_config.opt_string("mixed_filament_definitions");
        mixed_gradient_mode = std::clamp(mixed_gradient_mode, 0, 1);
        mixed_height_lower  = std::max(0.01f, mixed_height_lower);
        mixed_height_upper  = std::max(mixed_height_lower, mixed_height_upper);
        num_physical = new_full_config.option<ConfigOptionFloats>("filament_diameter") != nullptr
                           ? new_full_config.option<ConfigOptionFloats>("filament_diameter")->values.size() : 0;
        const ConfigOptionStrings *filament_colour_opt = new_full_config.option<ConfigOptionStrings>("filament_colour");
        std::vector<std::string> physical_filament_colors = filament_colour_opt ? filament_colour_opt->values : std::vector<std::string>();
        physical_filament_colors.resize(num_physical, "#26A69A");
        next_mixed_filaments.mixed_filaments().clear();
        next_mixed_filaments.load_custom_entries(mixed_custom_definitions, physical_filament_colors);
        next_mixed_filaments.apply_gradient_settings(mixed_gradient_mode, mixed_height_lower, mixed_height_upper, mixed_advanced_dither);
    }

    // Build the incoming Texture Mapping snapshot from the exact same
    // configuration snapshot. Its runtime range starts after FullSpectrum.
    const std::string texture_mapping_definitions =
        new_full_config.has("texture_mapping_definitions") ?
            new_full_config.opt_string("texture_mapping_definitions") : std::string();
    const ConfigOptionString *old_texture_definitions =
        m_full_print_config.option<ConfigOptionString>("texture_mapping_definitions");
    const bool texture_definitions_changed = texture_mapping_definitions !=
        (old_texture_definitions != nullptr ? old_texture_definitions->value : std::string());
    std::optional<std::string> old_texture_dependencies;
    if (texture_definitions_changed) {
        // Stop the worker before replacing its manager, even when this plate
        // will ultimately be able to keep its completed slicing milestones.
        std::scoped_lock<std::mutex> dependency_lock(this->state_mutex());
        this->call_cancel_callback();
        old_texture_dependencies = texture_mapping_print_dependency_signature(*this);
    }
    const TextureMappingIdContext texture_id_context =
        texture_mapping_id_context(num_physical, next_mixed_filaments);
    const TextureMappingLoadResult texture_load =
        next_texture_mapping.load_definitions(texture_mapping_definitions, texture_id_context);
    if (texture_load.read_only())
        throw SlicingError("Texture Mapping definitions are malformed, use an unsupported schema, or contain unknown fields; reset or repair them before slicing.");
    if (!next_texture_mapping.layout().executable())
        throw SlicingError(next_texture_mapping.layout().diagnostic.empty() ?
            "Texture Mapping runtime channel layout is not executable." :
            next_texture_mapping.layout().diagnostic);

    // Use only physical extruders actually referenced by the model/custom gcode.
    // Auto-generated mixed rows should not make a single-filament print look multi-filament.
    const auto used_extruders_normalize_started_at = std::chrono::steady_clock::now();
    std::vector<unsigned int> used_extruders = get_used_extruders(model, new_full_config, this->m_plate_index);

    // Gate 1: classify every referenced runtime ID before normalize_fdm_2,
    // PrintRegion creation, or runtime-ID indexed arrays. FullSpectrum remains
    // a black-box family here; only its already-known availability is checked.
    VirtualFilamentResolver virtual_filaments(num_physical,
                                               next_mixed_filaments,
                                               next_texture_mapping);
    if (!virtual_filaments.ready())
        throw SlicingError(virtual_filaments.diagnostic().empty() ?
            "Virtual filament layout is not executable." : virtual_filaments.diagnostic());
    for (const unsigned int runtime_id : used_extruders) {
        const ResolvedVirtualFilament resolved = virtual_filaments.resolve(runtime_id);
        if (resolved.kind == VirtualFilamentKind::Invalid)
            throw_missing_filament(runtime_id);
        if (resolved.kind == VirtualFilamentKind::FullSpectrum) {
            if (resolved.status == VirtualFilamentStatus::BrokenDefinition)
                throw SlicingError(MixedFilament::unavailable_message());
        } else if (resolved.kind == VirtualFilamentKind::TextureMappingZone) {
            if (resolved.status == VirtualFilamentStatus::Disabled)
                throw SlicingError("Referenced Texture Mapping zone " + std::to_string(runtime_id) +
                                   " is disabled.");
            if (resolved.status != VirtualFilamentStatus::Ready)
                throw SlicingError("Referenced Texture Mapping zone " + std::to_string(runtime_id) +
                                   " has a broken definition.");
        }
    }
    // Structured events and global/tool-order roles are not Texture assignment
    // locations. FullSpectrum may coexist on independent objects; conflicting
    // body paths are checked per object layer after regions have been built.
    // Ordinary custom G-code text remains untouched.
    auto reject_texture_location = [&](int runtime_id_1based, const std::string &location) {
        if (runtime_id_1based == 0)
            return;
        if (runtime_id_1based < 0)
            throw SlicingError("Negative filament assignment at " +
                               location + ".");
        const ResolvedVirtualFilament resolved =
            virtual_filaments.resolve(unsigned(runtime_id_1based));
        if (resolved.kind == VirtualFilamentKind::Invalid)
            throw_missing_filament(static_cast<unsigned int>(runtime_id_1based), location);
        if (resolved.kind == VirtualFilamentKind::FullSpectrum) {
            if (resolved.status != VirtualFilamentStatus::Ready)
                throw SlicingError(MixedFilament::unavailable_message());
        } else if (resolved.kind == VirtualFilamentKind::TextureMappingZone) {
            throw SlicingError("Texture Mapping zone " +
                               std::to_string(runtime_id_1based) +
                               " is not allowed at " + location + ".");
        }
    };

    // Print sequences are ordering hints over the complete N+M namespace, not
    // evidence that every listed slot is used. Accept allocated FullSpectrum
    // entries regardless of availability; actual assignments are validated
    // above. Texture IDs and values outside N+M are never valid order entries.
    auto validate_print_sequence_entry =
        [&](int runtime_id_1based, const std::string &location) {
            if (runtime_id_1based == 0)
                return;
            if (runtime_id_1based < 0) {
                throw SlicingError(
                    "Negative filament ID in print sequence at " + location + ".");
            }
            const ResolvedVirtualFilament resolved = virtual_filaments.resolve(
                static_cast<unsigned int>(runtime_id_1based));
            if (resolved.kind == VirtualFilamentKind::Invalid ||
                resolved.kind == VirtualFilamentKind::NoAssignment)
                throw_missing_filament(static_cast<unsigned int>(runtime_id_1based), location);
            if (resolved.kind == VirtualFilamentKind::TextureMappingZone) {
                throw SlicingError(
                    "Texture Mapping zone is not allowed in print sequence at " +
                    location + ".");
            }
        };

    // Classify every object-scoped assignment while retaining its concrete
    // location for diagnostics. Surface ownership is intentionally resolved
    // later from PrintObjectRegions rather than inferred from this ID scan.
    auto note_object_virtual_assignment = [&](int runtime_id_1based,
                                              const std::string &location) {
        if (runtime_id_1based == 0)
            return;
        if (runtime_id_1based < 0)
            throw SlicingError("Negative filament assignment at " +
                               location + ".");
        const ResolvedVirtualFilament resolved =
            virtual_filaments.resolve(static_cast<unsigned int>(runtime_id_1based));
        if (resolved.kind == VirtualFilamentKind::Invalid)
            throw_missing_filament(static_cast<unsigned int>(runtime_id_1based), location);
        if (resolved.kind == VirtualFilamentKind::FullSpectrum) {
            if (resolved.status != VirtualFilamentStatus::Ready)
                throw SlicingError(MixedFilament::unavailable_message());
            return;
        }
        if (resolved.kind != VirtualFilamentKind::TextureMappingZone)
            return;

        if (resolved.status == VirtualFilamentStatus::Disabled) {
            throw SlicingError("Texture Mapping zone " +
                               std::to_string(runtime_id_1based) +
                               " is disabled at " + location + ".");
        }
        if (resolved.status != VirtualFilamentStatus::Ready) {
            throw SlicingError("Texture Mapping zone " +
                               std::to_string(runtime_id_1based) +
                               " has a broken definition at " + location + ".");
        }
    };

    // Surface-color validation is ownership-sensitive and therefore runs in
    // TextureMappingSurfaceSampler after PrintObjectRegions have been built.

    const auto custom_gcode_it = model.plates_custom_gcodes.find(this->m_plate_index);
    if (custom_gcode_it != model.plates_custom_gcodes.end()) {
        for (size_t event_index = 0;
             event_index < custom_gcode_it->second.gcodes.size(); ++event_index) {
            const CustomGCode::Item &item = custom_gcode_it->second.gcodes[event_index];
            if (item.type == CustomGCode::Type::ToolChange ||
                item.type == CustomGCode::Type::ColorChange) {
                if (item.type == CustomGCode::Type::ColorChange &&
                    item.extruder > 0 && size_t(item.extruder) > num_physical) {
                    throw SlicingError(
                        "Structured ColorChange must reference a physical filament at plate " +
                        std::to_string(this->m_plate_index + 1) + " event #" +
                        std::to_string(event_index + 1) + ".");
                }
                reject_texture_location(
                    item.extruder,
                    "plate " + std::to_string(this->m_plate_index + 1) +
                    (item.type == CustomGCode::Type::ToolChange ?
                        " structured ToolChange #" : " structured ColorChange #") +
                    std::to_string(event_index + 1));
            }
        }
    }

    static constexpr const char *global_role_keys[] = {
        "wall_filament", "sparse_infill_filament", "solid_infill_filament",
        "support_filament", "support_interface_filament", "wipe_tower_filament"
    };
    for (const char *key : global_role_keys) {
        if (const ConfigOption *option = new_full_config.option(key))
            reject_texture_location(option->getInt(),
                                    std::string("global role '") + key + "'");
    }
    if (const ConfigOption *wipe =
            new_full_config.option("wipe_tower_filament")) {
        const int wipe_filament = wipe->getInt();
        if (wipe_filament > 0 && size_t(wipe_filament) > num_physical) {
            throw SlicingError(
                "Wipe tower filament must reference a physical filament.");
        }
    }

    static constexpr const char *non_wall_role_keys[] = {
        "sparse_infill_filament", "solid_infill_filament",
        "support_filament", "support_interface_filament"
    };
    std::vector<std::string> target_colors = new_full_config.option<ConfigOptionStrings>("filament_colour")->values;
    target_colors.resize(num_physical, "#26A69A");
    std::unordered_set<const ModelMaterial *> checked_materials;
    checked_materials.reserve(model.materials.size());
    for (size_t object_index = 0; object_index < model.objects.size(); ++object_index) {
        const ModelObject *model_object = model.objects[object_index];
        if (model_object == nullptr ||
            std::none_of(model_object->instances.begin(), model_object->instances.end(),
                         [](const ModelInstance *instance) {
                             return instance != nullptr && instance->is_printable();
                         }))
            continue;

        const TextureMappingZone *bound_zone = active_texture_mapping_object_zone(*model_object, next_texture_mapping);
        const bool object_bound = bound_zone != nullptr;
        const int inactive_legacy_wall = inactive_legacy_texture_mapping_wall(
            *model_object, next_texture_mapping);
        const bool independent_binding =
            texture_mapping_object_binding_stable_id(
                model_object->config).has_value();
        const auto validate_body_assignment = [&](int runtime_id, const std::string &location, bool body_role = true) {
            reject_texture_location(runtime_id, location);
            if (object_bound && body_role && runtime_id > 0 &&
                !resolve_texture_mapping_target_color(static_cast<unsigned int>(runtime_id), next_mixed_filaments,
                    target_colors))
                throw SlicingError("The Texture Mapping target color is unavailable at " + location + ".");
        };
        const auto validate_body_wall = [&](int runtime_id, const std::string &location) {
            if (object_bound && independent_binding)
                validate_body_assignment(runtime_id, location);
            else {
                const ConfigOption *legacy_wall =
                    model_object->config.option("wall_filament");
                if (object_bound && runtime_id != 0 &&
                    (legacy_wall == nullptr ||
                     runtime_id != legacy_wall->getInt()))
                    throw SlicingError("A wall assignment conflicts with the object's legacy Texture Mapping binding at " + location + ".");
                note_object_virtual_assignment(runtime_id, location);
            }
        };
        // Runtime assignment classification remains an early Gate 1 check.
        if (const ConfigOption *option =
                model_object->config.option("extruder"))
            validate_body_assignment(
                option->getInt(),
                "object " + std::to_string(object_index + 1) +
                    " assignment 'extruder'");
        if (const ConfigOption *option =
                model_object->config.option("wall_filament");
            option != nullptr && (inactive_legacy_wall == 0 || option->getInt() != inactive_legacy_wall)) {
            if (independent_binding)
                validate_body_assignment(
                    option->getInt(),
                    "object " + std::to_string(object_index + 1) +
                        " assignment 'wall_filament'");
            else
                note_object_virtual_assignment(
                    option->getInt(),
                    "object " + std::to_string(object_index + 1) +
                        " assignment 'wall_filament'");
        }
        for (const char *key : non_wall_role_keys) {
            if (const ConfigOption *option = model_object->config.option(key))
                validate_body_assignment(option->getInt(),
                    "object " + std::to_string(object_index + 1) +
                    " role '" + key + "'", std::string_view(key) != "support_filament" && std::string_view(key) != "support_interface_filament");
        }

        for (size_t volume_index = 0; volume_index < model_object->volumes.size(); ++volume_index) {
            const ModelVolume *volume = model_object->volumes[volume_index];
            if (volume == nullptr || (!volume->is_model_part() && !volume->is_modifier()))
                continue;

            const std::string volume_location =
                "object " + std::to_string(object_index + 1) + " volume " +
                std::to_string(volume_index + 1);
            // Facet-only IDs include compatibility recovery for old annotations
            // whose used-state cache was not serialized. Generic assignments are
            // validated independently at their concrete configuration locations.
            for (int runtime_id_1based : volume->get_mmu_segmentation_extruders()) {
                if (object_bound)
                    validate_body_assignment(runtime_id_1based, volume_location + " painted facet");
                else
                    note_object_virtual_assignment(runtime_id_1based, volume_location + " painted facet");
            }
            if (const ConfigOption *option =
                    volume->config.option("extruder"))
                validate_body_assignment(
                    option->getInt(),
                    volume_location + " assignment 'extruder'");
            if (const ConfigOption *option =
                    volume->config.option("wall_filament");
                option != nullptr && !(volume->is_model_part() && inactive_legacy_wall != 0 &&
                                       option->getInt() == inactive_legacy_wall))
                validate_body_wall(
                    option->getInt(),
                    volume_location + " assignment 'wall_filament'");
            for (const char *key : non_wall_role_keys) {
                if (const ConfigOption *option = volume->config.option(key))
                    validate_body_assignment(option->getInt(),
                        volume_location + " role '" + key + "'", std::string_view(key) != "support_filament" && std::string_view(key) != "support_interface_filament");
            }

            if (!volume->material_id().empty()) {
                const ModelMaterial *material = volume->material();
                if (material == nullptr)
                    throw SlicingError("A printable volume references a missing model material at " +
                                       volume_location + ".");
                if (object_bound || checked_materials.insert(material).second) {
                    const std::string material_location = volume_location + " material";
                    if (const ConfigOption *option = material->config.option("extruder"))
                        validate_body_assignment(
                            option->getInt(), material_location + " assignment 'extruder'");
                    if (const ConfigOption *option = material->config.option("wall_filament"))
                        validate_body_wall(
                            option->getInt(), material_location + " assignment 'wall_filament'");
                    for (const char *key : non_wall_role_keys) {
                        if (const ConfigOption *option = material->config.option(key))
                            validate_body_assignment(
                                option->getInt(), material_location + " role '" + key + "'", std::string_view(key) != "support_filament" && std::string_view(key) != "support_interface_filament");
                    }
                }
            }
        }

        size_t range_index = 0;
        for (const auto &layer_range : model_object->layer_config_ranges) {
            ++range_index;
            const std::string range_location =
                "object " + std::to_string(object_index + 1) + " layer range " +
                std::to_string(range_index);
            if (const ConfigOption *option =
                    layer_range.second.option("extruder"))
                validate_body_assignment(
                    option->getInt(),
                    range_location + " assignment 'extruder'");
            if (const ConfigOption *option =
                    layer_range.second.option("wall_filament"))
                validate_body_wall(
                    option->getInt(),
                    range_location + " assignment 'wall_filament'");
            for (const char *key : non_wall_role_keys) {
                if (const ConfigOption *option = layer_range.second.option(key))
                    validate_body_assignment(option->getInt(),
                        range_location + " role '" + key + "'", std::string_view(key) != "support_filament" && std::string_view(key) != "support_interface_filament");
            }
        }

        // The exact model-part source set is not knowable until regions exist.
    }

    if (const ConfigOptionInts *first_sequence =
            new_full_config.option<ConfigOptionInts>("first_layer_print_sequence")) {
        for (size_t index = 0; index < first_sequence->values.size(); ++index)
            validate_print_sequence_entry(first_sequence->values[index],
                "plate " + std::to_string(this->m_plate_index + 1) +
                " first-layer print sequence item " + std::to_string(index + 1));
    }
    const ConfigOptionInts *other_sequence =
        new_full_config.option<ConfigOptionInts>("other_layers_print_sequence");
    const ConfigOptionInt *other_sequence_count =
        new_full_config.option<ConfigOptionInt>("other_layers_print_sequence_nums");
    if (other_sequence_count != nullptr && other_sequence_count->value < 0)
        throw SlicingError(
            "The number of other-layer print sequences cannot be negative.");
    if (other_sequence_count != nullptr && other_sequence_count->value > 0) {
        if (other_sequence == nullptr || other_sequence->values.empty() ||
            other_sequence->values.size() %
                    size_t(other_sequence_count->value) !=
                0)
            throw SlicingError(
                "Other-layer print sequence data is malformed.");
        const size_t item_size =
            other_sequence->values.size() / size_t(other_sequence_count->value);
        if (item_size <= 2)
            throw SlicingError(
                "Other-layer print sequence data is malformed.");
        for (size_t group = 0;
             group < size_t(other_sequence_count->value); ++group) {
            for (size_t item = 2; item < item_size; ++item) {
                validate_print_sequence_entry(
                    other_sequence->values[group * item_size + item],
                    "plate " + std::to_string(this->m_plate_index + 1) +
                    " other-layer print sequence " + std::to_string(group + 1));
            }
        }
    }

    BOOST_LOG_TRIVIAL(warning) << "[SLICE_PREFLIGHT_TIMING] stage=USED_EXTRUDERS_NORMALIZE elapsed_ms="
                               << std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - used_extruders_normalize_started_at)
                                      .count();
    int used_filaments = int(count_used_physical_extruders(used_extruders, next_mixed_filaments, next_texture_mapping, num_physical));
    if (new_full_config.opt_bool("single_extruder_multi_material"))
        used_filaments = std::max(
            used_filaments,
            int(max_used_physical_filament_id(used_extruders, num_physical,
                                              next_mixed_filaments, next_texture_mapping)));

    //new_full_config.normalize_fdm(used_filaments);
    new_full_config.normalize_fdm_1();
    t_config_option_keys changed_keys = new_full_config.normalize_fdm_2(objects().size(), used_filaments,
        is_multi_diameter_execution_candidate(new_full_config));
    if (changed_keys.size() > 0) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", got changed_keys, size=%1%")%changed_keys.size();
        for (int i = 0; i < changed_keys.size(); i++)
        {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", i=%1%, key=%2%")%i %changed_keys[i];
        }
    }

    // Normalize legacy automatic mappings before diffing, while preserving the
    // prepared project map for printers with explicit nozzle mapping support.
    normalize_automatic_filament_mapping(new_full_config,
        max_used_physical_filament_id(used_extruders, num_physical,
                                     next_mixed_filaments, next_texture_mapping));

    const ConfigOption* enable_support_option = new_full_config.option("enable_support");
    if (enable_support_option && enable_support_option->getBool())
        m_support_used = true;
    else
        m_support_used = false;

    // Preserve automatic support selection; Print::validate checks the used nozzle diameters.

    {
        const auto& o = model.objects;
        const auto opt_has_scarf_joint_seam = [](const DynamicConfig& c) {
            return c.has("seam_slope_type") && c.opt_enum<SeamScarfType>("seam_slope_type") != SeamScarfType::None;
        };
        const bool has_scarf_joint_seam = std::any_of(o.begin(), o.end(), [&new_full_config, &opt_has_scarf_joint_seam](ModelObject* obj) {
            return obj->get_config_value<ConfigOptionEnum<SeamScarfType>>(new_full_config, "seam_slope_type")->value != SeamScarfType::None ||
                   std::any_of(obj->volumes.begin(), obj->volumes.end(), [&opt_has_scarf_joint_seam](const ModelVolume* v) { return opt_has_scarf_joint_seam(v->config.get());}) ||
                   std::any_of(obj->layer_config_ranges.begin(), obj->layer_config_ranges.end(), [&opt_has_scarf_joint_seam](const auto& r) { return opt_has_scarf_joint_seam(r.second.get());});
        });

        if (has_scarf_joint_seam) {
            new_full_config.set("has_scarf_joint_seam", true);
        }

        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ", has_scarf_joint_seam:" << has_scarf_joint_seam;
    }

    const auto *filament_map_option = new_full_config.option<ConfigOptionInts>("filament_map");
    const std::vector<int> configured_filament_map = filament_map_option == nullptr
        ? std::vector<int>() : filament_map_option->values;
    const auto *filament_diameters = new_full_config.option<ConfigOptionFloats>("filament_diameter");
    const size_t logical_filament_count = filament_diameters == nullptr ? 0 : filament_diameters->size();
    const DynamicPrintConfig effective_retraction_config = materialize_filament_retraction_config(
        new_full_config, configured_filament_map, logical_filament_count);

    // Clear material IDs from the previous project when the new one omits them.
    new_full_config.option("filament_ids", true);

    // Find modified keys of the various configs. Retraction values are already materialized by logical tool.
    //BBS: add plate index
    t_config_option_keys print_diff       = print_config_diffs(m_config, new_full_config, effective_retraction_config, this->m_plate_index);
    t_config_option_keys full_config_diff = full_print_config_diffs(m_full_print_config, new_full_config, this->m_plate_index);
    if (is_multi_diameter_execution_candidate(m_config) &&
        is_multi_diameter_execution_candidate(new_full_config)) {
        // The effective tower and support settings depend on the plate. Compare the authored
        // values here so an unchanged Save keeps the finished slice.
        for (const char *key : {"enable_prime_tower", "independent_support_layer_height"}) {
            const auto *old_value = m_full_print_config.option<ConfigOptionBool>(key);
            const auto *new_value = new_full_config.option<ConfigOptionBool>(key);
            if (old_value && new_value && old_value->value == new_value->value)
                print_diff.erase(std::remove(print_diff.begin(), print_diff.end(), key), print_diff.end());
        }
    }
    {
        // [SUB-APPLY] debug breadcrumb: capture the relevant sublayer fields.
        auto full_opt = new_full_config.option<ConfigOptionBool>("enable_mixed_color_sublayer", false);
        auto cfg_opt  = m_config.option<ConfigOptionBool>("enable_mixed_color_sublayer", false);
        auto full_old = m_full_print_config.option<ConfigOptionBool>("enable_mixed_color_sublayer", false);
        const bool in_pd = std::find(print_diff.begin(), print_diff.end(), "enable_mixed_color_sublayer") != print_diff.end();
        const bool in_fd = std::find(full_config_diff.begin(), full_config_diff.end(), "enable_mixed_color_sublayer") != full_config_diff.end();
        std::string pd_str;
        for (auto& k : print_diff) { if (k == "enable_mixed_color_sublayer") pd_str += k + " "; }
    }
    // [SUB-APPLY] enable_mixed_color_sublayer is a dynamic-only config key: it is
    // added to the global PrintConfigDef but is not a member of PrintConfig / PrintObjectConfig.
    // Because of that print_config_diffs() (which iterates over m_config.keys()) never sees
    // it and would never include it in print_diff / invalidate_state_by_config_options(),
    // leaving ToolOrdering (psWipeTower) stale when the user toggles the checkbox.  Detect the
    // value change here and add the key to print_diff manually so the slice step is properly
    // invalidated.
    {
        const std::string sub_key = "enable_mixed_color_sublayer";
        const ConfigOptionBool *new_sub = new_full_config.option<ConfigOptionBool>(sub_key, false);
        const ConfigOptionBool *old_sub = m_full_print_config.option<ConfigOptionBool>(sub_key, false);
        const bool new_v  = new_sub ? new_sub->value : false;
        const bool old_v  = old_sub ? old_sub->value : false;
        const bool differ = (new_sub != nullptr) && (old_sub == nullptr || old_v != new_v);
        if (differ &&
            std::find(print_diff.begin(), print_diff.end(), sub_key) == print_diff.end())
        {
            print_diff.emplace_back(sub_key);
        }
    }
    // These plate-level sequence choices are dynamic-only config keys: they are
    // not members of PrintConfig, so print_config_diffs() cannot see them.
    // Add them explicitly to the print diff so changing Gray safe invalidates
    // the tool-ordering and slicing stages.
    for (const char *sequence_choice_key : {"first_layer_sequence_choice", "other_layers_sequence_choice"}) {
        const ConfigOption *new_choice = new_full_config.option(sequence_choice_key, false);
        const ConfigOption *old_choice = m_full_print_config.option(sequence_choice_key, false);
        const bool changed = (new_choice == nullptr) != (old_choice == nullptr) ||
            (new_choice != nullptr && old_choice != nullptr && *new_choice != *old_choice);
        if (changed && std::find(print_diff.begin(), print_diff.end(), sequence_choice_key) == print_diff.end())
            print_diff.emplace_back(sequence_choice_key);
    }
    // Per-nozzle bridge spans are dynamic-only and must invalidate the mixed-diameter tower.
    if (is_multi_diameter_execution_candidate(new_full_config)) {
        for (const char *key : wipe_tower_bridge_span_keys) {
            const ConfigOption *old_value = m_full_print_config.option(key);
            const ConfigOption *new_value = new_full_config.option(key);
            if ((old_value == nullptr) != (new_value == nullptr) ||
                (old_value && new_value && *old_value != *new_value)) {
                print_diff.emplace_back(key);
                // The full diff only scans incoming keys. Reload even if an old project omits this row.
                if (full_config_diff.empty())
                    full_config_diff.emplace_back(key);
                break;
            }
        }
    }
    // Collect changes to object and region configs.
    t_config_option_keys object_diff      = m_default_object_config.diff(new_full_config);
    t_config_option_keys region_diff      = m_default_region_config.diff(new_full_config);

    // Adding a brand-new mixed filament only appends an unpainted virtual filament.
    // Every previously painted/used mixed filament keeps its virtual ID and
    // geometry, so an already computed slice result and the exported G-code stay
    // valid. In that append-only case, drop "mixed_filament_definitions" from the
    // diffs so neither the slice step (print_diff) nor the G-code export step
    // (full_config_diff) gets invalidated. The config baselines are still synced
    // below so subsequent diffs compare against the new definition string.
    bool mixed_defs_append_only = false;
    {
        const bool in_print_diff = std::find(print_diff.begin(), print_diff.end(), "mixed_filament_definitions") != print_diff.end();
        const bool in_full_diff  = std::find(full_config_diff.begin(), full_config_diff.end(), "mixed_filament_definitions") != full_config_diff.end();
        if (in_print_diff || in_full_diff) {
            const ConfigOptionString *old_defs = m_config.option<ConfigOptionString>("mixed_filament_definitions");
            const ConfigOptionString *new_defs = new_full_config.option<ConfigOptionString>("mixed_filament_definitions");
            const std::string old_str = old_defs ? old_defs->value : std::string();
            const std::string new_str = new_defs ? new_defs->value : std::string();
            if (MixedFilamentManager::is_definitions_change_append_only(old_str, new_str)) {
                mixed_defs_append_only = true;
                print_diff.erase(std::remove(print_diff.begin(), print_diff.end(), "mixed_filament_definitions"), print_diff.end());
                full_config_diff.erase(std::remove(full_config_diff.begin(), full_config_diff.end(), "mixed_filament_definitions"), full_config_diff.end());
            }
        }
    }

    // Preview Result Colors is project display state only. Keep it out of both
    // slicing and G-code-export invalidation while synchronizing the config
    // baselines below so subsequent apply() calls compare against the live value.
    const bool texture_preview_settings_changed =
        std::find(print_diff.begin(), print_diff.end(),
                  "texture_mapping_global_settings") != print_diff.end() ||
        std::find(full_config_diff.begin(), full_config_diff.end(),
                  "texture_mapping_global_settings") != full_config_diff.end();
    if (texture_preview_settings_changed) {
        print_diff.erase(
            std::remove(print_diff.begin(), print_diff.end(),
                        "texture_mapping_global_settings"),
            print_diff.end());
        full_config_diff.erase(
            std::remove(full_config_diff.begin(), full_config_diff.end(),
                        "texture_mapping_global_settings"),
            full_config_diff.end());
    }

    // Compare this key after synchronizing the actual objects and regions of
    // this Print. Another plate's Zone edit must not invalidate slicing or
    // G-code export just because the complete project definition JSON changed.
    if (texture_definitions_changed) {
        const auto remove_definitions = [](t_config_option_keys &keys) {
            keys.erase(std::remove(keys.begin(), keys.end(),
                                   "texture_mapping_definitions"), keys.end());
        };
        remove_definitions(print_diff);
        remove_definitions(full_config_diff);
    }

    // These selections are dynamic-only. They may change validity even when
    // the projected numerical values happen to be identical, so do not reuse
    // a slice or compatibility result from the previous recipe/target.
    bool nozzle_type_selection_changed = false;
    if (type_based_runtime || has_nozzle_type_parameters(m_full_print_config)) {
        for (const char *key : {"printer_nozzle_types", "print_nozzle_types", "filament_nozzle_types",
                                "multi_nozzle_diameter_mode", "filament_diameter_map", "printer_variant"}) {
            const ConfigOption *old_value = m_full_print_config.option(key);
            const ConfigOption *new_value = new_full_config.option(key);
            if ((old_value == nullptr) != (new_value == nullptr) ||
                (old_value != nullptr && new_value != nullptr && *old_value != *new_value)) {
                nozzle_type_selection_changed = true;
                break;
            }
        }
    }
    // Do not use the ApplyStatus as we will use the max function when updating apply_status.
    unsigned int apply_status = APPLY_STATUS_UNCHANGED;
    const bool process_variant_mapping_changed = nozzle_type_selection_changed ||
        m_process_variant_source_indices != process_variant_source_indices ||
        m_process_variant_context != process_variant_context;
    auto update_config_status = [&apply_status](bool invalidated)
        { apply_status = std::max<unsigned int>(apply_status, invalidated ? APPLY_STATUS_INVALIDATED : APPLY_STATUS_CHANGED); };
    if (texture_definitions_changed)
        update_config_status(false);
    if (! (print_diff.empty() && object_diff.empty() && region_diff.empty())) {
        update_config_status(false);
        //BBS: add more logs
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", got print_diff %1%, object_diff %2%, region_diff %3%, set status to APPLY_STATUS_CHANGED")%print_diff.size() %object_diff.size() %region_diff.size();
    }

    // Grab the lock for the Print / PrintObject milestones.
	std::scoped_lock<std::mutex> lock(this->state_mutex());
    // A pose edit invalidates the exported G-code, but the previous local
    // extrusion area still tells us whether the same tower fits its new pose.
    if (m_execution_tower_preview && is_step_done_unguarded(psGCodeExport) &&
        std::any_of(print_diff.begin(), print_diff.end(), MultiDiameter::is_tower_placement_option))
        m_moved_tower_preview = m_execution_tower_preview;

    if (process_variant_mapping_changed) {
        this->call_cancel_callback();
        update_config_status(this->invalidate_all_steps());
        for (PrintObject* object : m_objects)
            update_config_status(object->invalidate_all_steps());
        m_process_variant_source_indices = process_variant_source_indices;
        m_process_variant_context = process_variant_context;
    }

    // The following call may stop the background processing.
    if (! print_diff.empty())
        update_config_status(this->invalidate_state_by_config_options(new_full_config, print_diff));

    // Apply variables to placeholder parser. The placeholder parser is used by G-code export,
    // which should be stopped if print_diff is not empty.
    size_t num_extruders   = m_config.filament_diameter.size();
    bool   num_extruders_changed  = process_variant_mapping_changed;
    if (! full_config_diff.empty()) {
        //BBS: add more logs
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" %1%: found full_config_diff changed.")%__LINE__;
        //update_config_status(this->invalidate_steps({psWipeTower, psGCodeExport}));
        update_config_status(this->invalidate_step(psGCodeExport));
        m_placeholder_parser.clear_config();
        // Set the profile aliases for the PrintBase::output_filename()
		m_placeholder_parser.set("print_preset",              new_full_config.option("print_settings_id")->clone());
		m_placeholder_parser.set("filament_preset",           new_full_config.option("filament_settings_id")->clone());
		m_placeholder_parser.set("printer_preset",            new_full_config.option("printer_settings_id")->clone());
		// Keep placeholders on the same logical-tool indexed retraction config used by slicing and G-code.
		// see "Placeholders do not respect filament overrides." GH issue #3649
		m_placeholder_parser.apply_config(effective_retraction_config);
	    // It is also safe to change m_config now after this->invalidate_state_by_config_options() call.
	    m_config.apply_only(new_full_config, print_diff, true);
	    //FIXME use move semantics once ConfigBase supports it.
        // Effective retraction values may differ from the physical-nozzle values in new_full_config.
        // As long as these config options don't reallocate memory when copying, we are safe overriding a value, which is in use by a worker thread.
	    m_config.apply(effective_retraction_config);
	    // Handle changes to object config defaults
	    m_default_object_config.apply_only(new_full_config, object_diff, true);
	    // Handle changes to regions config defaults
	    m_default_region_config.apply_only(new_full_config, region_diff, true);
        //m_full_print_config = std::move(new_full_config);
        m_full_print_config = new_full_config;
        {
            // [SUB-APPLY] after m_config and m_full_print_config are updated.
            auto cfg2  = m_config.option<ConfigOptionBool>("enable_mixed_color_sublayer", false);
            auto full2 = m_full_print_config.option<ConfigOptionBool>("enable_mixed_color_sublayer", false);
            const bool in_pd2 = std::find(print_diff.begin(), print_diff.end(), "enable_mixed_color_sublayer") != print_diff.end();
        }
        if (num_extruders != m_config.filament_diameter.size()) {
            num_extruders = m_config.filament_diameter.size();
            num_extruders_changed = true;
        }
    }

    // For an append-only mixed-filament change we removed "mixed_filament_definitions"
    // from the diffs above to avoid invalidating slice/G-code. Still copy the new
    // definition string into the config baselines so the next apply() compares
    // against the current definitions (otherwise a later real edit could be missed).
    if (mixed_defs_append_only) {
        const t_config_option_keys mixed_defs_key = { "mixed_filament_definitions" };
        m_config.apply_only(new_full_config, mixed_defs_key, true);
        m_full_print_config.apply_only(new_full_config, mixed_defs_key, true);
    }
    if (texture_definitions_changed) {
        const t_config_option_keys definitions_key = { "texture_mapping_definitions" };
        m_config.apply_only(new_full_config, definitions_key, true);
        m_full_print_config.apply_only(new_full_config, definitions_key, true);
    }
    if (texture_preview_settings_changed) {
        const t_config_option_keys preview_settings_key = {
            "texture_mapping_global_settings"
        };
        m_config.apply_only(new_full_config, preview_settings_key, true);
        m_full_print_config.apply_only(new_full_config, preview_settings_key, true);
    }

    // Configuration invalidation has finished against the complete old snapshot.
    // Publish the validated managers only after the new config is synchronized.
    m_mixed_filament_mgr = std::move(next_mixed_filaments);
    m_texture_mapping_mgr = std::move(next_texture_mapping);

    // The checked layout is the single authority for N + M + T. Disabled and
    // broken Texture zones retain slots; only deletion releases one.
    const TextureMappingLayout &runtime_layout = texture_mapping_manager().layout();
    if (!runtime_layout.executable() || !runtime_layout.total_runtime_channels)
        throw SlicingError(runtime_layout.diagnostic.empty() ?
            "Texture Mapping runtime channel layout is not executable." : runtime_layout.diagnostic);
    const size_t num_total_filaments = *runtime_layout.total_runtime_channels;

    const auto changes_tower_inputs = [](const t_config_option_keys &keys) {
        return std::any_of(keys.begin(), keys.end(), [](const std::string &key) {
            return !MultiDiameter::is_tower_placement_option(key);
        });
    };
    if (texture_definitions_changed || process_variant_mapping_changed || !object_diff.empty() || !region_diff.empty() ||
        changes_tower_inputs(print_diff) || changes_tower_inputs(full_config_diff)) {
        m_model_geometry_cache.reset();
        m_outside_bed_tower_preview.reset();
        m_moved_tower_preview.reset();
    }
    const auto update_apply_status = [&](bool invalidated) {
        m_model_geometry_cache.reset();
        m_outside_bed_tower_preview.reset();
        m_moved_tower_preview.reset();
        update_config_status(invalidated);
    };

    ModelObjectStatusDB model_object_status_db;

    // 1) Synchronize model objects.
    bool print_regions_reshuffled = false;
    if (model.id() != m_model.id()) {
        // Kill everything, initialize from scratch.
        // Stop background processing.
        this->call_cancel_callback();
        update_apply_status(this->invalidate_all_steps());
        for (PrintObject *object : m_objects) {
            model_object_status_db.add(*object->model_object(), ModelObjectStatus::Deleted);
			update_apply_status(object->invalidate_all_steps());
			delete object;
        }
        m_objects.clear();
        print_regions_reshuffled = true;
        m_model.assign_copy(model);
		for (const ModelObject *model_object : m_model.objects)
			model_object_status_db.add(*model_object, ModelObjectStatus::New);
    } else {
        // Capture controls before switching plates: pauses are plate state,
        // independent of object geometry and configuration option keys.
        const CustomGCode::Info old_custom_gcode = m_model.get_curr_plate_custom_gcodes();
        const bool control_plate_changed = m_model.curr_plate_index != model.curr_plate_index;
        m_model.curr_plate_index = model.curr_plate_index;
        CustomGCode::Info new_custom_gcode = model.get_curr_plate_custom_gcodes();

        if (control_plate_changed || old_custom_gcode != new_custom_gcode) {
            update_apply_status(num_extruders_changed ||
                // Tool change G-codes are applied as color changes for a single extruder printer, no need to invalidate tool ordering.
                //FIXME The tool ordering may be invalidated unnecessarily if the custom_gcode_per_print_z.mode is not applicable
                // to the active print / model state, and then it is reset, so it is being applicable, but empty, thus the effect is the same.
                (num_extruders > 1 && custom_per_printz_gcodes_tool_changes_differ(old_custom_gcode.gcodes, new_custom_gcode.gcodes)) ?
                // The Tool Ordering and the Wipe Tower are no more valid.
                this->invalidate_steps({ psWipeTower, psGCodeExport }) :
                // There is no change in Tool Changes stored in custom_gcode_per_print_z, therefore there is no need to update Tool Ordering.
                this->invalidate_step(psGCodeExport));
            m_model.plates_custom_gcodes[m_model.curr_plate_index] = new_custom_gcode;
        }
        if (model_object_list_equal(m_model, model)) {
            // The object list did not change.
			for (const ModelObject *model_object : m_model.objects)
				model_object_status_db.add(*model_object, ModelObjectStatus::Old);
        } else if (model_object_list_extended(m_model, model)) {
            // Add new objects. Their volumes and configs will be synchronized later.
            //BBS: we don't need to set invalid here, we judge it by comparing the print_object list
            //update_apply_status(this->invalidate_step(psGCodeExport));
            for (const ModelObject *model_object : m_model.objects)
                model_object_status_db.add(*model_object, ModelObjectStatus::Old);
            for (size_t i = m_model.objects.size(); i < model.objects.size(); ++ i) {
                model_object_status_db.add(*model.objects[i], ModelObjectStatus::New);
                m_model.objects.emplace_back(ModelObject::new_copy(*model.objects[i]));
				m_model.objects.back()->set_model(&m_model);
            }
            //BBS: add more logs
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" %1%: new model objects added.")%__LINE__;
        } else {
            //BBS: add more logs
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" %1%: model object changed.")%__LINE__;
            // Reorder the objects, add new objects.
            // First stop background processing before shuffling or deleting the PrintObjects in the object list.
            this->call_cancel_callback();
            //BBS: we don't need to set invalid here, we judge it by comparing the print_object list
            //update_apply_status(this->invalidate_step(psGCodeExport));
            // Second create a new list of objects.
            std::vector<ModelObject*> model_objects_old(std::move(m_model.objects));
            m_model.objects.clear();
            m_model.objects.reserve(model.objects.size());
            auto by_id_lower = [](const ModelObject *lhs, const ModelObject *rhs){ return lhs->id() < rhs->id(); };
            std::sort(model_objects_old.begin(), model_objects_old.end(), by_id_lower);
            for (const ModelObject *mobj : model.objects) {
                auto it = std::lower_bound(model_objects_old.begin(), model_objects_old.end(), mobj, by_id_lower);
                if (it == model_objects_old.end() || (*it)->id() != mobj->id()) {
                    // New ModelObject added.
					m_model.objects.emplace_back(ModelObject::new_copy(*mobj));
					m_model.objects.back()->set_model(&m_model);
                    model_object_status_db.add(*mobj, ModelObjectStatus::New);
                } else {
                    // Existing ModelObject re-added (possibly moved in the list).
                    m_model.objects.emplace_back(*it);
                    model_object_status_db.add(*mobj, ModelObjectStatus::Moved);
                }
            }
            bool deleted_any = false;
			for (ModelObject *&model_object : model_objects_old)
                if (model_object_status_db.add_if_new(*model_object, ModelObjectStatus::Deleted))
                    deleted_any = true;
                else
                    // Do not delete this ModelObject instance.
                    model_object = nullptr;
            if (deleted_any) {
                // Detach borrowers while every owner is still alive. Support-only
                // sharing also holds raw layer pointers, even without shared model layers.
                for (PrintObject* object : m_objects) {
                    const PrintObject* owner = object->get_shared_support_object();
                    if (owner != nullptr && model_object_status_db.get(*owner->model_object()).status == ModelObjectStatus::Deleted) {
                        object->clear_shared_object_unguarded();
                        update_apply_status(true);
                    }
                }
                // Delete PrintObjects of the deleted ModelObjects.
                PrintObjectPtrs print_objects_old = std::move(m_objects);
                m_objects.clear();
                m_objects.reserve(print_objects_old.size());
                for (PrintObject *print_object : print_objects_old) {
                    const ModelObjectStatus &status = model_object_status_db.get(*print_object->model_object());
                    if (status.status == ModelObjectStatus::Deleted) {
                        update_apply_status(print_object->invalidate_all_steps());
                        delete print_object;
                    } else
                        m_objects.emplace_back(print_object);
                }
                for (ModelObject *model_object : model_objects_old)
                    delete model_object;
                print_regions_reshuffled = true;
            }
        }
    }

    // 2) Map print objects including their transformation matrices.
    PrintObjectStatusDB print_object_status_db(m_objects);

    // Compare every bound object's material snapshot before synchronizing it:
    // one material can be referenced by several objects in this Print.
    std::unordered_set<t_model_material_id> bound_target_materials;
    for (const ModelObject *incoming_object : model.objects)
        if (active_texture_mapping_object_zone(*incoming_object, texture_mapping_manager()) != nullptr)
            for (const ModelVolume *volume : incoming_object->volumes)
                if (!volume->material_id().empty() && volume->material() != nullptr)
                    bound_target_materials.insert(volume->material_id());

    // 3) Synchronize ModelObjects & PrintObjects.
    const std::initializer_list<ModelVolumeType> solid_or_modifier_types { ModelVolumeType::MODEL_PART, ModelVolumeType::NEGATIVE_VOLUME, ModelVolumeType::PARAMETER_MODIFIER };
    for (size_t idx_model_object = 0; idx_model_object < model.objects.size(); ++ idx_model_object) {
        ModelObject       &model_object        = *m_model.objects[idx_model_object];
        ModelObjectStatus &model_object_status = const_cast<ModelObjectStatus&>(model_object_status_db.reuse(model_object));
		const ModelObject &model_object_new    = *model.objects[idx_model_object];
        if (model_object_status.status == ModelObjectStatus::New)
            // PrintObject instances will be added in the next loop.
            continue;
        // Update the ModelObject instance, possibly invalidate the linked PrintObjects.
        assert(model_object_status.status == ModelObjectStatus::Old || model_object_status.status == ModelObjectStatus::Moved);
        // Check whether a model part volume was added or removed, their transformations or order changed.
        // Only volume IDs, volume types, transformation matrices and their order are checked, configuration and other parameters are NOT checked.
        bool solid_or_modifier_differ   = model_volume_list_changed(model_object, model_object_new, solid_or_modifier_types) ||
                                          model_mmu_segmentation_data_changed(model_object, model_object_new) ||
                                          model_surface_color_data_changed(model_object, model_object_new) ||
                                          (model_object_new.is_mm_painted() && num_extruders_changed ) ||
                                          model_fuzzy_skin_data_changed(model_object, model_object_new);
        // These process scalars also support sparse object overrides, including
        // historical volume-only mappings outside the object-binding path below.
        for (const char *key : {"texture_mapping_max_outer_wall_width",
                                "texture_mapping_min_outer_wall_width", "texture_mapping_global_strength"}) {
            const ConfigOption *previous = model_object.config.option(key);
            const ConfigOption *incoming = model_object_new.config.option(key);
            solid_or_modifier_differ |= (previous != nullptr) != (incoming != nullptr) ||
                (previous != nullptr && incoming != nullptr && previous->serialize() != incoming->serialize());
        }
        // Target colors are intentionally absent from executable region roles.
        // Rebuild bound geometry when a base/material assignment changes even
        // if normalizing to the same palette leaves every PrintRegion equal.
        const bool has_object_binding =
            active_texture_mapping_object_zone(model_object, texture_mapping_manager()) != nullptr ||
            active_texture_mapping_object_zone(model_object_new, texture_mapping_manager()) != nullptr;
        if (has_object_binding) {
            bool target_config_changed = !model_object.config.timestamp_matches(model_object_new.config);
            if (!target_config_changed && model_object.volumes.size() == model_object_new.volumes.size()) {
                for (size_t volume_index = 0; volume_index < model_object.volumes.size(); ++volume_index) {
                    const ModelVolume &old_volume = *model_object.volumes[volume_index];
                    const ModelVolume &new_volume = *model_object_new.volumes[volume_index];
                    const auto material_target = [](const ModelVolume &volume) {
                        const ModelMaterial *material = volume.material_id().empty() ? nullptr : volume.material();
                        const ConfigOption *target = material == nullptr ? nullptr : material->config.option("extruder");
                        return target == nullptr ? 0 : target->getInt();
                    };
                    target_config_changed |= !old_volume.config.timestamp_matches(new_volume.config) ||
                        old_volume.material_id() != new_volume.material_id() ||
                        material_target(old_volume) != material_target(new_volume);
                }
            }
            if (!target_config_changed && model_object.layer_config_ranges.size() == model_object_new.layer_config_ranges.size()) {
                auto old_range = model_object.layer_config_ranges.begin();
                auto new_range = model_object_new.layer_config_ranges.begin();
                for (; old_range != model_object.layer_config_ranges.end(); ++old_range, ++new_range)
                    target_config_changed |= !old_range->second.timestamp_matches(new_range->second);
            }
            solid_or_modifier_differ |= target_config_changed;
        }
        bool supports_differ            = model_volume_list_changed(model_object, model_object_new, ModelVolumeType::SUPPORT_BLOCKER) ||
                                          model_volume_list_changed(model_object, model_object_new, ModelVolumeType::SUPPORT_ENFORCER);
        bool layer_height_ranges_differ = ! layer_height_ranges_equal(model_object.layer_config_ranges, model_object_new.layer_config_ranges, model_object_new.layer_height_profile.empty());
        bool model_origin_translation_differ = model_object.origin_translation != model_object_new.origin_translation;
        bool brim_points_differ = model_brim_points_data_changed(model_object, model_object_new);
        auto print_objects_range        = print_object_status_db.get_range(model_object);
        // The list actually can be empty if all instances are out of the print bed.
        //assert(print_objects_range.begin() != print_objects_range.end());
        // All PrintObjects in print_objects_range shall point to the same prints_objects_regions
        if (print_objects_range.begin() != print_objects_range.end()) {
            model_object_status.print_object_regions = print_objects_range.begin()->print_object->m_shared_regions;
            model_object_status.print_object_regions->ref_cnt_inc();
        }
        if (solid_or_modifier_differ || model_origin_translation_differ || layer_height_ranges_differ ||
            ! model_object.layer_height_profile.timestamp_matches(model_object_new.layer_height_profile)) {
            // The very first step (the slicing step) is invalidated. One may freely remove all associated PrintObjects.
            model_object_status.print_object_regions_status =
                model_object_status.print_object_regions == nullptr || model_origin_translation_differ || layer_height_ranges_differ ?
                // Drop print_objects_regions.
                ModelObjectStatus::PrintObjectRegionsStatus::Invalid :
                // Reuse bounding boxes of print_objects_regions for ModelVolumes with unmodified transformation.
                ModelObjectStatus::PrintObjectRegionsStatus::PartiallyValid;
            for (const PrintObjectStatus &print_object_status : print_objects_range) {
                update_apply_status(print_object_status.print_object->invalidate_all_steps());
                const_cast<PrintObjectStatus&>(print_object_status).status = PrintObjectStatus::Deleted;
            }
            if (model_object_status.print_object_regions_status == ModelObjectStatus::PrintObjectRegionsStatus::PartiallyValid)
                // Drop everything from PrintObjectRegions but those VolumeExtents (of their particular ModelVolumes) that are still valid.
                print_objects_regions_invalidate_keep_some_volumes(*model_object_status.print_object_regions, model_object.volumes, model_object_new.volumes);
            else if (model_object_status.print_object_regions != nullptr)
                model_object_status.print_object_regions->clear();
            // Copy content of the ModelObject including its ID, do not change the parent.
            model_object.assign_copy(model_object_new);
        } else {
            model_object_status.print_object_regions_status = ModelObjectStatus::PrintObjectRegionsStatus::Valid;
            if (supports_differ || model_custom_supports_data_changed(model_object, model_object_new)) {
                // First stop background processing before shuffling or deleting the ModelVolumes in the ModelObject's list.
                if (supports_differ) {
                    this->call_cancel_callback();
                    update_apply_status(false);
                }
                // Invalidate just the supports step.
                for (const PrintObjectStatus &print_object_status : print_objects_range)
                    update_apply_status(print_object_status.print_object->invalidate_step(posSupportMaterial));
                if (supports_differ) {
                    // Copy just the support volumes.
                    model_volume_list_update_supports(model_object, model_object_new);
                }
            } else if (model_custom_seam_data_changed(model_object, model_object_new)) {
                update_apply_status(this->invalidate_step(psGCodeExport));
            }
            if (brim_points_differ) {
                model_object.brim_points = model_object_new.brim_points;
                update_apply_status(this->invalidate_all_steps());
            }
        }
        if (! solid_or_modifier_differ) {
            // Synchronize Object's config.
            bool object_config_changed = ! model_object.config.timestamp_matches(model_object_new.config);
			if (object_config_changed)
				model_object.config.assign_config(model_object_new.config);
            if (! object_diff.empty() || object_config_changed || num_extruders_changed ) {
                PrintObjectConfig new_config = PrintObject::object_config_from_model_object(
                    m_default_object_config, model_object, num_extruders, process_variant_source_indices, &process_variant_context);
                for (const PrintObjectStatus &print_object_status : print_object_status_db.get_range(model_object)) {
                    t_config_option_keys diff = print_object_status.print_object->config().diff(new_config);
                    if (! diff.empty()) {
                        update_apply_status(print_object_status.print_object->invalidate_state_by_config_options(print_object_status.print_object->config(), new_config, diff));
                        print_object_status.print_object->config_apply_only(new_config, diff, true);
                    }
                }
            }
            // A part-level beam setting also controls wall support in the mixed-diameter model plan.
            // Region config comparisons do not see this object/part option.
            if (uses_multi_diameter_execution()) {
                for (const PrintObjectStatus &status : print_objects_range) {
                    const bool fallback = status.print_object->config().interlocking_beam.value;
                    if (MultiDiameter::requests_interlocking_wall_shells(model_object, fallback) !=
                        MultiDiameter::requests_interlocking_wall_shells(model_object_new, fallback))
                        update_apply_status(status.print_object->invalidate_step(posPrepareInfill));
                }
            }
            // Synchronize (just copy) the remaining data of ModelVolumes (name, config, custom supports data).
            //FIXME What to do with m_material_id?
			model_volume_list_copy_configs(model_object /* dst */, model_object_new /* src */, ModelVolumeType::MODEL_PART);
			model_volume_list_copy_configs(model_object /* dst */, model_object_new /* src */, ModelVolumeType::PARAMETER_MODIFIER);
            layer_height_ranges_copy_configs(model_object.layer_config_ranges /* dst */, model_object_new.layer_config_ranges /* src */);
            // Copy the ModelObject name, input_file and instances. The instances will be compared against PrintObject instances in the next step.
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(" inputname: %1%") %model_object_new.input_file;
            model_object.name       = model_object_new.name;
            model_object.input_file = model_object_new.input_file;
            // Only refresh ModelInstances if there is any change.
            if (model_object.instances.size() != model_object_new.instances.size() ||
            	! std::equal(model_object.instances.begin(), model_object.instances.end(), model_object_new.instances.begin(), [](auto l, auto r){ return l->id() == r->id(); })) {
            	// G-code generator accesses model_object.instances to generate sequential print ordering matching the Plater object list.
            	update_apply_status(this->invalidate_step(psGCodeExport));
	            model_object.clear_instances();
	            model_object.instances.reserve(model_object_new.instances.size());
	            for (const ModelInstance *model_instance : model_object_new.instances) {
	                model_object.instances.emplace_back(new ModelInstance(*model_instance));
	                model_object.instances.back()->set_model_object(&model_object);
	            }
	        } else if (! std::equal(model_object.instances.begin(), model_object.instances.end(), model_object_new.instances.begin(),
	        		[](auto l, auto r){ return l->print_volume_state == r->print_volume_state && l->printable == r->printable &&
	        						           l->get_transformation().get_matrix().isApprox(r->get_transformation().get_matrix()); })) {
	        	// If some of the instances changed, the bounding box of the updated ModelObject is likely no more valid.
	        	// This is safe as the ModelObject's bounding box is only accessed from this function, which is called from the main thread only.
	 			model_object.invalidate_bounding_box();


	        	// Synchronize the content of instances.
	        	auto new_instance = model_object_new.instances.begin();
				for (auto old_instance = model_object.instances.begin(); old_instance != model_object.instances.end(); ++ old_instance, ++ new_instance) 
                {
//                     //����������ƶ��ȱ任����Ҫ��֧�����¼���
//                     //��bug https://zentao.creality.com/zentao/bug-view-14157.html
//                     bool is_transform = !((*old_instance)->get_transformation().get_matrix().isApprox((*new_instance)->get_transformation().get_matrix()));
//                      if (is_transform)
//                      {
//                          for (const PrintObjectStatus& print_object_status : print_objects_range)
//                          {
//                              update_apply_status(print_object_status.print_object->invalidate_step(posSupportMaterial));
//                          }
//                      }

					(*old_instance)->set_transformation((*new_instance)->get_transformation());
                    (*old_instance)->print_volume_state = (*new_instance)->print_volume_state;
                    (*old_instance)->printable 		    = (*new_instance)->printable;
  				}
	        }
        }
    }

    // Material IDs live on volumes, but the color selection lives in the
    // Model's shared material table. Preserve existing material objects and
    // unrelated attributes/configuration while synchronizing this target key.
    for (const t_model_material_id &material_id : bound_target_materials) {
        const auto incoming_entry = model.materials.find(material_id);
        const ModelMaterial *incoming = incoming_entry == model.materials.end() ? nullptr : incoming_entry->second;
        if (incoming == nullptr)
            continue;
        ModelMaterial *stored = m_model.get_material(material_id);
        if (stored == nullptr || stored->id() != incoming->id()) {
            m_model.add_material(material_id, *incoming);
        } else if (const ConfigOption *target = incoming->config.option("extruder"); target != nullptr) {
            const ConfigOption *previous = stored->config.option("extruder");
            if (previous == nullptr || previous->getInt() != target->getInt())
                stored->config.set("extruder", target->getInt());
        } else {
            stored->config.erase("extruder");
        }
    }

    // The managers and ModelConfigs now use the incoming namespace, while
    // existing PrintObjects may still own regions from the previous namespace.
    // Derive instance scaling from the incoming body/support assignments rather
    // than resolving those stale regions. Structured G-code does not shape models.
    const PhysicalFilamentCandidateResolution incoming_shrinkage_usage =
        resolve_runtime_filament_candidates(
            get_used_extruders(model, new_full_config, this->m_plate_index, false),
            num_physical, mixed_filament_manager(), texture_mapping_manager());
    if (!incoming_shrinkage_usage.complete())
        throw SlicingError("An unavailable filament is referenced by the incoming shrinkage assignments.");
    std::vector<unsigned int> incoming_shrinkage_filaments;
    incoming_shrinkage_filaments.reserve(incoming_shrinkage_usage.physical_ids_1based.size());
    for (const unsigned int physical_id : incoming_shrinkage_usage.physical_ids_1based)
        incoming_shrinkage_filaments.emplace_back(physical_id - 1);
    const Vec3d incoming_shrinkage_compensation =
        this->shrinkage_compensation(incoming_shrinkage_filaments);

    // 4) Generate PrintObjects from ModelObjects and their instances.
    {
        PrintObjectPtrs print_objects_new;
        print_objects_new.reserve(std::max(m_objects.size(), m_model.objects.size()));
        bool new_objects = false;
        // Walk over all new model objects and check, whether there are matching PrintObjects.
        for (ModelObject *model_object : m_model.objects) 
        {
            ModelObjectStatus &model_object_status = const_cast<ModelObjectStatus&>(model_object_status_db.reuse(*model_object));
            model_object_status.print_instances    = print_objects_from_model_object(*model_object, incoming_shrinkage_compensation);

            //creality belt
            //old_printable_area = config.option<ConfigOptionPoints>("printable_area", true)->values;
            //old_exclude_area   = config.option<ConfigOptionPoints>("bed_exclude_area", true)->values;
            //if (old_printable_area.size() >= 4) {
            //    old_printable_width = (int) (old_printable_area[2].x() - old_printable_area[0].x());
            //    old_printable_depth = (int) (old_printable_area[2].y() - old_printable_area[0].y());
            //}

            auto   _area = new_full_config.option<ConfigOptionPoints>("printable_area")->values;
            double w     = (int) (_area[2].x() - _area[0].x());
            double d     = (int) (_area[2].y() - _area[0].y());

            
            //if (new_full_config.option<ConfigOptionBool>("machine_is_belt")->getBool()==true)
            //{
            //    for (int n = 0; n < model_object_status.print_instances.size(); n++) {

            //         Geometry::Transformation offset;
            //        //offset.set_offset(Axis::Y, -model_object_status.print_instances[n].trafo_offset.y());
            //         //offset.set_offset(Axis::Z, -model_object_status.print_instances[n].trafo_offset.z());
            //        //auto offset = Transform3d::Identity();
            //        model_object_status.print_instances[n].belt_tranfo = beltXForm(offset.get_matrix(), 45.0f) /** model_object_status.print_instances[n].trafo*/;
            //        //model_object_status.print_instances[n].belt_tranfo.data()[14] += model_object_status.print_instances[n].trafo.data()[14];
            //    }
            //}
            if (0/*new_full_config.option<ConfigOptionBool>("machine_is_belt")->getBool() == true*/) {
                if (model_object->instances.size() == model_object->volumes.size()) 
                {
                    for (int n = 0; n < model_object->volumes.size(); n++) 
                    {
                        Geometry::Transformation model_instance_transformation = model_object->instances[n]->get_transformation();
                        indexed_triangle_set     its                           = model_object->volumes[n]->mesh().its;

                        its_transform(its, model_instance_transformation.get_matrix());
                        //its_transform(its, beltXForm(Transform3d::Identity(), 45.0f));
                        model_object->volumes[n]->set_world_mesh(std::move(its));
                    }

                    //// Get current model exact bounding box
                    //const Slic3r::BoundingBoxf3& obj_box = model_object->belt_bounding_box_exact();
                    //Vec3d                        offset(0.0, model_instance_transformation.data()[13] - obj_box.min.y(), -obj_box.min.z());
                    //// Apply translation transform
                    //Geometry::Transformation _trafo2;
                    //_trafo2.set_offset(offset);
                    //for (int n = 0; n < model_object->volumes.size(); n++) 
                    //{
                    //    Geometry::Transformation model_instance_transformation = model_object->instances[n]->get_transformation();
                    //    indexed_triangle_set     its                           = model_object->volumes[n]->world_mesh().its;
                    //    its_transform(its, _trafo2.get_matrix());
                    //    model_object->volumes[n]->set_world_mesh(std::move(its));
                    //    its;
                    //}
                }
            }

            std::vector<const PrintObjectStatus*> old;
            old.reserve(print_object_status_db.count(*model_object));
            for (const PrintObjectStatus &print_object_status : print_object_status_db.get_range(*model_object))
                if (print_object_status.status != PrintObjectStatus::Deleted)
                    old.emplace_back(&print_object_status);
            // Generate a list of trafos and XY offsets for instances of a ModelObject
            // Producing the config for PrintObject on demand, caching it at print_object_last.
            const PrintObject *print_object_last = nullptr;
            auto print_object_apply_config = [this, &print_object_last, model_object, num_extruders, &process_variant_source_indices, &process_variant_context](PrintObject *print_object) {
                print_object->config_apply(print_object_last ?
                    print_object_last->config() :
                    PrintObject::object_config_from_model_object(m_default_object_config, *model_object, num_extruders, process_variant_source_indices, &process_variant_context));
                print_object_last = print_object;
            };
            double offset = model_object->current_min_y();
            if (old.empty()) {
                // Simple case, just generate new instances.
                for (PrintObjectTrafoAndInstances &print_instances : model_object_status.print_instances) {
                    PrintObject *print_object = new PrintObject(this, model_object, print_instances.trafo, std::move(print_instances.instances));
                    //print_object->set_belt_trafo(print_instances.belt_tranfo);
                    print_object_apply_config(print_object);
                    print_objects_new.emplace_back(print_object);
                    // print_object_status.emplace(PrintObjectStatus(print_object, PrintObjectStatus::New));
                    new_objects = true;
                }
                continue;
            }
            // Complex case, try to merge the two lists.
            // Sort the old lexicographically by their trafos.
            std::sort(old.begin(), old.end(), [](const PrintObjectStatus *lhs, const PrintObjectStatus *rhs){ return transform3d_lower(lhs->trafo, rhs->trafo); });
            // Merge the old / new lists.
            auto it_old = old.begin();
            for (PrintObjectTrafoAndInstances &new_instances : model_object_status.print_instances) {
				for (; it_old != old.end() && transform3d_lower((*it_old)->trafo, new_instances.trafo); ++ it_old);
				if (it_old == old.end() || ! transform3d_equal((*it_old)->trafo, new_instances.trafo)) {
                    // This is a new instance (or a set of instances with the same trafo). Just add it.
                    PrintObject *print_object = new PrintObject(this, model_object, new_instances.trafo, std::move(new_instances.instances));
                    print_object_apply_config(print_object);
                    print_objects_new.emplace_back(print_object);
                    // print_object_status.emplace(PrintObjectStatus(print_object, PrintObjectStatus::New));
                    new_objects = true;
                    if (it_old != old.end())
                        const_cast<PrintObjectStatus*>(*it_old)->status = PrintObjectStatus::Deleted;
                } else {
                    // The PrintObject already exists and the copies differ.
					PrintBase::ApplyStatus status = (*it_old)->print_object->set_instances(std::move(new_instances.instances));
                    //(*it_old)->print_object->set_offset_miny(model_object->current_min_y());
                    if (status != PrintBase::APPLY_STATUS_UNCHANGED)
						update_apply_status(status == PrintBase::APPLY_STATUS_INVALIDATED);
					print_objects_new.emplace_back((*it_old)->print_object);
					const_cast<PrintObjectStatus*>(*it_old)->status = PrintObjectStatus::Reused;
				}
            }


           for (ModelObject* model_object : m_model.objects) 
           {
                for (PrintObject* print_object : m_objects) 
                {
                    //print_object->set_belt_trafo(print_instances.belt_tranfo);
                    int a = 0;
                }
            }




        }

        if (0/*new_full_config.option<ConfigOptionBool>("machine_is_belt")->getBool() == true*/) {
            //if (model_object->instances.size() == model_object->volumes.size()) {
            //    for (int n = 0; n < model_object->volumes.size(); n++) {
            //        Geometry::Transformation model_instance_transformation = model_object->instances[n]->get_transformation();
            //        indexed_triangle_set     its                           = model_object->volumes[n]->mesh().its;

            //        its_transform(its, model_instance_transformation.get_matrix());
            //        its_transform(its, beltXForm(Transform3d::Identity(), 45.0f));

            //        model_object->volumes[n]->set_world_mesh(std::move(its));
            //    }
            //}

            Slic3r::BoundingBoxf3 all_box;
            bool                  is_first = true;
            for (ModelObject* model_object : m_model.objects) 
            {
                // Get current model exact bounding box
                const Slic3r::BoundingBoxf3& obj_box = model_object->belt_bounding_box_exact();
                


                if (model_object->instances.size() == model_object->volumes.size()) 
                {
                    for (int n = 0; n < model_object->volumes.size(); n++) {
                        Geometry::Transformation model_instance_transformation = model_object->instances[n]->get_transformation();
                        // Apply translation transform
                        Vec3d offset(0.0, -obj_box.min.y(), -obj_box.min.z()+ model_instance_transformation.get_offset().y());
                        Geometry::Transformation _trafo2;
                        _trafo2.set_offset(offset);


                        indexed_triangle_set     its                           = model_object->volumes[n]->world_mesh().its;
                        its_transform(its, _trafo2.get_matrix());
                        model_object->volumes[n]->set_world_mesh(std::move(its));
                        its;
                    }
                }
            }


            //for (PrintObject* object : m_objects) {
            //    object->set_belt(true);
            //    //object->reset_trafo();
            //}
        }

        if (m_objects != print_objects_new) {
            //BBS: add more logs
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" %1%: found print object changed.")%__LINE__;
            this->call_cancel_callback();
			update_apply_status(this->invalidate_all_steps());
            // Geometry/transform edits can replace a PrintObject without deleting
            // its ModelObject. Detach its borrowers before releasing the old owner.
            for (PrintObject* object : m_objects) {
                const PrintObject* owner = object->get_shared_support_object();
                if (owner != nullptr && std::find(print_objects_new.begin(), print_objects_new.end(), owner) == print_objects_new.end()) {
                    object->clear_shared_object_unguarded();
                    update_apply_status(true);
                }
            }
            m_objects = print_objects_new;
            // Delete the PrintObjects marked as Unknown or Deleted.
            bool deleted_objects = false;
            for (const PrintObjectStatus &pos : print_object_status_db)
                if (pos.status == PrintObjectStatus::Unknown || pos.status == PrintObjectStatus::Deleted) {
                    update_apply_status(pos.print_object->invalidate_all_steps());
                    delete pos.print_object;
					deleted_objects = true;
                }
			if (new_objects || deleted_objects)
                update_apply_status(this->invalidate_steps({ psSkirtBrim, psWipeTower, psGCodeExport }));
			if (new_objects)
	            update_apply_status(false);
            print_regions_reshuffled = true;
        }
        print_object_status_db.clear();

       if (new_full_config.option<ConfigOptionBool>("machine_is_belt")->getBool() == true) {
            for (PrintObject* object : m_objects) {
                object->set_belt(true);
            }
        }

        // BBS
        for (PrintObject* object : m_objects) {
            auto ept_iter = std::find(print_diff.begin(), print_diff.end(), "enable_prime_tower");
            if (/*object->config().adaptive_layer_height &&*/ ept_iter != print_diff.end()) {
                update_apply_status(object->invalidate_step(posSlice));
            }
        }
    }

    //BBS: check the config again
    const auto new_used_extruders_started_at = std::chrono::steady_clock::now();
    std::vector<unsigned int> new_used_extruders = get_used_extruders(model, new_full_config, this->m_plate_index);
    BOOST_LOG_TRIVIAL(warning) << "[SLICE_PREFLIGHT_TIMING] stage=USED_EXTRUDERS_FINAL_NORMALIZE elapsed_ms="
                               << std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - new_used_extruders_started_at)
                                      .count();
    int new_used_filaments = int(count_used_physical_extruders(new_used_extruders, mixed_filament_manager(), texture_mapping_manager(), num_extruders));
    if (new_full_config.opt_bool("single_extruder_multi_material"))
        new_used_filaments = std::max(
            new_used_filaments,
            int(max_used_physical_filament_id(new_used_extruders, num_extruders,
                                              mixed_filament_manager(), texture_mapping_manager())));
    t_config_option_keys new_changed_keys = new_full_config.normalize_fdm_2(objects().size(), new_used_filaments,
                is_multi_diameter_execution_candidate(new_full_config));
    if (new_changed_keys.size() > 0) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", got new_changed_keys, size=%1%")%new_changed_keys.size();
        for (int i = 0; i < new_changed_keys.size(); i++)
        {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", i=%1%, key=%2%")%i %new_changed_keys[i];
        }

        update_apply_status(false);

        // The following call may stop the background processing.
        update_apply_status(this->invalidate_state_by_config_options(new_full_config, new_changed_keys));

        update_apply_status(this->invalidate_step(psGCodeExport));

        if (full_config_diff.empty()) {
            //BBS: previous empty
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" %1%: full_config_diff previous empty, need to apply now.")%__LINE__;

            m_placeholder_parser.clear_config();
            // Set the profile aliases for the PrintBase::output_filename()
            m_placeholder_parser.set("print_preset",              new_full_config.option("print_settings_id")->clone());
            m_placeholder_parser.set("filament_preset",           new_full_config.option("filament_settings_id")->clone());
            m_placeholder_parser.set("printer_preset",            new_full_config.option("printer_settings_id")->clone());

            m_placeholder_parser.apply_config(effective_retraction_config);
        }
        // It is also safe to change m_config now after this->invalidate_state_by_config_options() call.
        m_config.apply_only(new_full_config, new_changed_keys, true);
        m_config.apply(effective_retraction_config);
        // Handle changes to object config defaults
        m_default_object_config.apply_only(new_full_config, new_changed_keys, true);
        // Handle changes to regions config defaults
        m_default_region_config.apply_only(new_full_config, new_changed_keys, true);
        m_full_print_config = std::move(new_full_config);
    }

    // All regions now have distinct settings.
    // Check whether applying the new region config defaults we would get different regions,
    // update regions or create regions from scratch.
    for (auto it_print_object = m_objects.begin(); it_print_object != m_objects.end();) {
        // Find the range of PrintObjects sharing the same associated ModelObject.
        auto                it_print_object_end  = it_print_object;
        PrintObject        &print_object         = *(*it_print_object);
        const ModelObject  &model_object         = *print_object.model_object();
        ModelObjectStatus  &model_object_status  = const_cast<ModelObjectStatus&>(model_object_status_db.reuse(model_object));
        PrintObjectRegions *print_object_regions = model_object_status.print_object_regions;
        for (++ it_print_object_end; it_print_object_end != m_objects.end() && (*it_print_object)->model_object() == (*it_print_object_end)->model_object(); ++ it_print_object_end)
            assert((*it_print_object_end)->m_shared_regions == nullptr || (*it_print_object_end)->m_shared_regions == print_object_regions);
        if (print_object_regions == nullptr) {
            print_object_regions = new PrintObjectRegions{};
            model_object_status.print_object_regions = print_object_regions;
            print_object_regions->ref_cnt_inc();
        }
        //std::vector<unsigned int> painting_extruders;
        //if (const auto &volumes = print_object.model_object()->volumes;
        //    num_extruders  > 1 &&
        //    std::find_if(volumes.begin(), volumes.end(), [](const ModelVolume *v) { return ! v->mmu_segmentation_facets.empty(); }) != volumes.end()) {
        //    //FIXME be more specific! Don't enumerate extruders that are not used for painting!
        //    painting_extruders.assign(num_extruders , 0);
        //    std::iota(painting_extruders.begin(), painting_extruders.end(), 1);
        //}
        std::vector<unsigned int> painting_extruders;
        if (const auto& volumes = print_object.model_object()->volumes;
            num_extruders > 1 && std::find_if(volumes.begin(), volumes.end(),
                                              [](const ModelVolume* v) { return !v->mmu_segmentation_facets.empty(); }) != volumes.end()) {
            std::array<bool, static_cast<size_t>(EnforcerBlockerType::ExtruderMax) + 1> used_facet_states{};
            for (const ModelVolume* volume : volumes) {
                for (int runtime_id_1based : volume->get_mmu_segmentation_extruders()) {
                    assert(runtime_id_1based > 0 && static_cast<size_t>(runtime_id_1based) < used_facet_states.size());
                    if (runtime_id_1based > 0 && static_cast<size_t>(runtime_id_1based) < used_facet_states.size())
                        used_facet_states[static_cast<size_t>(runtime_id_1based)] = true;
                }
            }

            for (size_t state_idx = static_cast<size_t>(EnforcerBlockerType::Extruder1); state_idx < used_facet_states.size(); ++state_idx) {
                if (used_facet_states[state_idx])
                    painting_extruders.emplace_back(state_idx);
            }
        }
        // BBS: Use total filament count (physical + allocated mixed slots) for region clamping,
        // so that mixed filament base colors are not clamped to extruder 1.
        const size_t total_num_extruders = num_total_filaments;
        if (model_object_status.print_object_regions_status == ModelObjectStatus::PrintObjectRegionsStatus::Valid) {
            // Verify that the trafo for regions & volume bounding boxes thus for regions is still applicable.
            auto invalidate = [it_print_object, it_print_object_end, update_apply_status]() {
                for (auto it = it_print_object; it != it_print_object_end; ++ it)
                    if ((*it)->m_shared_regions != nullptr)
                        update_apply_status((*it)->invalidate_all_steps());
            };
            if (print_object_regions) {
                bool compatible = trafos_differ_in_rotation_by_z_and_mirroring_by_xy_only(print_object_regions->trafo_bboxes, model_object_status.print_instances.front().trafo);
                if (!compatible && m_config.machine_is_belt) {
                    // Belt/tilted: refresh cached trafo instead of invalidating everything.
                    print_object_regions->trafo_bboxes = model_object_status.print_instances.front().trafo;
                    compatible = trafos_differ_in_rotation_by_z_and_mirroring_by_xy_only(print_object_regions->trafo_bboxes, model_object_status.print_instances.front().trafo);
                }
                if (!compatible) {
                    invalidate();
                    print_object_regions->clear();
                    model_object_status.print_object_regions_status = ModelObjectStatus::PrintObjectRegionsStatus::Invalid;
                    print_regions_reshuffled = true;
                } else if (verify_update_print_object_regions(
                    print_object.model_object()->volumes,
                    m_default_region_config,
                    total_num_extruders,
                    painting_extruders,
                    mixed_filament_manager(),
                    num_extruders,
                    texture_mapping_manager(),
                    *print_object_regions,
                    [it_print_object, it_print_object_end, &update_apply_status](const PrintRegionConfig &old_config, const PrintRegionConfig &new_config, const t_config_option_keys &diff_keys) {
                        for (auto it = it_print_object; it != it_print_object_end; ++it)
                            if ((*it)->m_shared_regions != nullptr)
                                update_apply_status((*it)->invalidate_state_by_config_options(old_config, new_config, diff_keys));
                    },
                    process_variant_source_indices, &process_variant_context)) {
                    // Regions are valid, just keep them.
                } else {
                    // Regions were reshuffled.
                    invalidate();
                    // At least reuse layer ranges and bounding boxes of ModelVolumes.
                    model_object_status.print_object_regions_status = ModelObjectStatus::PrintObjectRegionsStatus::PartiallyValid;
                    print_regions_reshuffled = true;
                }
            }
        }

        if (print_object_regions == nullptr || model_object_status.print_object_regions_status != ModelObjectStatus::PrintObjectRegionsStatus::Valid || print_object_regions->layer_ranges.empty()) {
            // Layer ranges with their associated configurations. Remove overlaps between the ranges
            // and create the regions from scratch.
            print_object_regions = generate_print_object_regions(
                print_object_regions,
                print_object.model_object()->volumes,
                LayerRanges(print_object.model_object()->layer_config_ranges),
                m_default_region_config,
                model_object_status.print_instances.front().trafo,
                total_num_extruders,
                print_object.is_mm_painted() ? 0.f : float(print_object.config().xy_contour_compensation.value),
                painting_extruders,
                mixed_filament_manager(),
                num_extruders,
                texture_mapping_manager(),
                process_variant_source_indices,
                &process_variant_context,
                print_object.is_fuzzy_skin_painted());
        }
        for (auto it = it_print_object; it != it_print_object_end; ++it)
            if ((*it)->m_shared_regions) {
                assert((*it)->m_shared_regions == print_object_regions);
            } else {
                (*it)->m_shared_regions = print_object_regions;
                print_object_regions->ref_cnt_inc();
            }
        it_print_object = it_print_object_end;
    }

    if (print_regions_reshuffled) {
        // Update Print::m_print_regions from objects.
        struct cmp { bool operator() (const PrintRegion *l, const PrintRegion *r) const { return *l == *r; } };
        std::set<const PrintRegion*, cmp> region_set;
        m_print_regions.clear();
        PrintObjectRegions *print_object_regions = nullptr;
        for (PrintObject *print_object : m_objects)
            if (print_object_regions != print_object->m_shared_regions) {
                print_object_regions = print_object->m_shared_regions;
                for (std::unique_ptr<Slic3r::PrintRegion> &print_region : print_object_regions->all_regions)
                    if (auto it = region_set.find(print_region.get()); it == region_set.end()) {
                        int print_region_id = int(m_print_regions.size());
                        m_print_regions.emplace_back(print_region.get());
                        print_region->m_print_region_id = print_region_id;
                    } else {
                        print_region->m_print_region_id = (*it)->print_region_id();
                    }
            }
    }

    // Native support receipts freeze the full print's seam contract. Object
    // deletion/replacement or a region-only edit can invalidate that contract
    // without invalidating support through the ordinary step graph. Rebuild
    // from the real producer instead of retaining an unusable receipt.
    for (PrintObject* object : m_objects) {
        // apply() already owns state_mutex(); use the guarded-by-caller query.
        if (object->get_shared_support_object() != nullptr || !object->is_step_done_unguarded(posSupportMaterial)) continue;
        for (const SupportLayer* layer : object->support_layers()) {
            // Organic and ordinary shell programs also capture the plate's object
            // identities/regions. Rebuild their snapshots after a structural edit.
            if (print_regions_reshuffled &&
                ((layer->organic_receiver_metadata && layer->organic_receiver_metadata->native_snapshot) ||
                 (layer->ordinary_receiver_metadata && layer->ordinary_receiver_metadata->native_snapshot))) {
                update_apply_status(object->invalidate_step(posSupportMaterial));
                break;
            }
            if (!layer->tree_receiver_metadata || !layer->tree_receiver_metadata->native_continuity) continue;
            if (!FlushReceiver::native_tree_continuity_configuration_valid(*object, *layer))
                update_apply_status(object->invalidate_step(posSupportMaterial));
            break;
        }
    }

    if (texture_definitions_changed) {
        const auto new_texture_dependencies = texture_mapping_print_dependency_signature(*this);
        if (!old_texture_dependencies || !new_texture_dependencies ||
            *old_texture_dependencies != *new_texture_dependencies) {
            // Referenced Zones or the runtime namespace changed. Keep normal
            // posSlice invalidation and all its dependent milestones.
            update_apply_status(this->invalidate_state_by_config_options(
                m_full_print_config, { "texture_mapping_definitions" }));
        }
    }

    // Keep the final runtime route on unchanged applies: an automatic mapping is
    // restored after slicing, and must not invalidate a completed preview on Save.
    if (apply_status != APPLY_STATUS_UNCHANGED) {
        std::string reason;
        const double single_nozzle = this->resolve_single_diameter_layering_nozzle(&reason);
        auto sequential_tools = resolve_sequential_tools();
        if (std::abs(single_nozzle - m_single_diameter_layering_nozzle) > EPSILON || sequential_tools != m_sequential_tools) {
            // Stop background readers before changing the layer stack of the plate.
            for (PrintObject *object : m_objects)
                update_apply_status(object->invalidate_all_steps());
            m_single_diameter_layering_nozzle = single_nozzle;
            m_sequential_tools = std::move(sequential_tools);
        }
        if (multi_nozzle_diameter_mode_enabled(m_config))
            BOOST_LOG_TRIVIAL(warning) << "[K3 layering route] stage=apply route="
                << (uses_per_object_vase_layering() ? "native_vase" : uses_per_object_sequential_layering() ? "native_by_object" :
                    single_nozzle > EPSILON ? "native_single_diameter" : "fine_grid")
                << " nozzle=" << single_nozzle << " reason=" << reason;
    }

    const bool tower_enabled = resolved_prime_tower_enabled();
    if (tower_enabled != m_config.enable_prime_tower.value) {
        update_apply_status(this->invalidate_state_by_config_options(m_full_print_config, {"enable_prime_tower"}));
        m_config.enable_prime_tower.value = tower_enabled;
    }
    const bool independent_support = resolved_independent_support_layer_height();
    if (independent_support != m_config.independent_support_layer_height.value) {
        update_apply_status(this->invalidate_state_by_config_options(m_full_print_config,
            {"independent_support_layer_height"}));
        m_config.independent_support_layer_height.value = independent_support;
        for (PrintObject *object : m_objects) {
            // Native single-diameter raft gaps also move the model's Z stack.
            if (object->has_raft())
                update_apply_status(object->invalidate_step(posSlice));
            object->m_slicing_params.valid = false;
        }
    }

    if (apply_status != APPLY_STATUS_UNCHANGED && is_multi_diameter_execution_candidate(m_config)) {
        m_placeholder_parser.set("enable_prime_tower", tower_enabled);
        m_placeholder_parser.set("independent_support_layer_height", independent_support);
    }

    // Update SlicingParameters for each object where the SlicingParameters is not valid.
    // If it is not valid, then it is ensured that PrintObject.m_slicing_params is not in use
    // (posSlicing and posSupportMaterial was invalidated).
    for (PrintObject *object : m_objects)
    {
        // Legacy export resolves automatic support once for geometry/tool order.
        // The model support planner instead resolves each final contact interval.
        // Re-read authored values so that automatic (zero) remains distinguishable
        // from an explicit material when entering that planner.
        if (type_based_runtime) {
            PrintObjectConfig support_config = PrintObject::object_config_from_model_object(
                m_default_object_config, *object->model_object(), num_extruders,
                process_variant_source_indices, &process_variant_context);
            const bool planned_support = MultiDiameter::uses_support_merge_plan(*object);
            if (!planned_support && multi_nozzle_diameter_mode_enabled(m_full_print_config) &&
                (support_config.enable_support.value || support_config.raft_layers.value > 0 ||
                 (uses_per_object_sequential_layering() && support_config.enforce_support_layers.value > 0))) {
                const int body = int(resolve_support_filament(*object, false, &support_config));
                const int interface_filament = int(resolve_support_filament(*object, true, &support_config));
                support_config.support_filament.value = body;
                support_config.support_interface_filament.value = interface_filament;
            }
            t_config_option_keys support_diff;
            if (support_config.support_filament != object->config().support_filament)
                support_diff.emplace_back("support_filament");
            if (support_config.support_interface_filament != object->config().support_interface_filament)
                support_diff.emplace_back("support_interface_filament");
            if (!support_diff.empty()) {
                update_apply_status(object->invalidate_state_by_config_options(object->config(), support_config, support_diff));
                object->config_apply_only(support_config, support_diff, true);
                if (planned_support)
                    BOOST_LOG_TRIVIAL(warning) << "[K3 support selection] object=" << object->id().id
                        << " authored_base=" << support_config.support_filament.value
                        << " authored_interface=" << support_config.support_interface_filament.value;
            }
        }
        object->update_slicing_parameters();
        m_support_used |= object->config().enable_support;

        if(object->has_support_message())
            object->invalidate_steps({posSupportMaterial});
    }

    m_machine_vender->apply_config(&m_full_print_config);
#ifdef _DEBUG
    check_model_ids_equal(m_model, model);
#endif /* _DEBUG */

	//BBS: add timestamp logic
	if (apply_status != APPLY_STATUS_UNCHANGED)
		m_modified_count++;
	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" %1%: finished,  this %2%, m_modified_count %3%, apply_status %4%, m_support_used %5%")%__LINE__ %this %m_modified_count %apply_status %m_support_used;
	
    return static_cast<ApplyStatus>(apply_status);
}

} // namespace Slic3r
