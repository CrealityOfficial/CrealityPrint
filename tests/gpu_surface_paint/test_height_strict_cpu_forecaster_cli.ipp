// Explicit CPU-only mode. Not called by the default registered CPU case.
#include "test_height_strict_cpu_forecaster.ipp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/BuildVolume.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/AcceptedHeightInput.hpp"
#include <nlohmann/json.hpp>
#include <wx/app.h>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <type_traits>

namespace strict_height_forecaster_cli {
using Json = nlohmann::json;
namespace fs = std::filesystem;

inline std::string fingerprint(const std::string& bytes)
{
    // Diagnostic byte fingerprint, explicitly not SHA256/authentication. The
    // later immutable outer freeze must additionally SHA256-pin every file.
    uint64_t value = 14695981039346656037ull;
    for (const unsigned char byte : bytes) { value ^= byte; value *= 1099511628211ull; }
    std::ostringstream text; text << std::hex << std::setfill('0') << std::setw(16) << value;
    return text.str();
}
inline std::string read_bytes(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    require(bool(in), "forecaster input file unavailable");
    const std::string bytes((std::istreambuf_iterator<char>(in)), {});
    require(in.eof() || !in.fail(), "forecaster input read failed");
    return bytes;
}
inline void write_fresh(const fs::path& path, const Json& value)
{
    require(!fs::exists(path) && !fs::is_symlink(fs::symlink_status(path)), "forecaster evidence must be fresh");
    std::ofstream out(path, std::ios::binary | std::ios::out);
    require(bool(out), "forecaster evidence cannot be created");
    out << value.dump(2) << '\n'; out.close();
    require(bool(out), "forecaster evidence write/close failed");
}
inline Json file_fingerprint(const fs::path& path)
{
    const auto bytes = read_bytes(path);
    return {{"path", path.generic_string()}, {"bytes", bytes.size()},
        {"fingerprint_algorithm", "fnv1a64_binary_v1"}, {"fingerprint", fingerprint(bytes)}};
}
template<class Derived> Json values(const Eigen::MatrixBase<Derived>& value)
{
    require(value.allFinite(),"nonfinite CPU numeric evidence cannot be serialized as null");
    if(value.cols()==1) {
        Json vector=Json::array();
        for(Eigen::Index i=0;i<value.rows();++i)vector.push_back(value(i));
        return vector;
    }
    Json rows = Json::array();
    for (Eigen::Index r=0; r<value.rows(); ++r) {
        Json row = Json::array();
        for (Eigen::Index c=0; c<value.cols(); ++c) row.push_back(value(r,c));
        rows.push_back(std::move(row));
    }
    return rows;
}
template<class Derived> Json f32_bits(const Eigen::MatrixBase<Derived>& value)
{
    static_assert(std::is_same_v<typename Derived::Scalar,float>);
    require(value.allFinite(),"nonfinite source/hit float cannot be a conditional certificate");
    Json out = Json::array();
    for (Eigen::Index i=0; i<value.size(); ++i) {
        uint32_t bits = 0u; const float actual = value(i); std::memcpy(&bits,&actual,sizeof bits);
        out.push_back(bits);
    }
    return out;
}
template<class Record> Json u32_words(const Record& record)
{
    static_assert(std::is_trivially_copyable_v<Record> && sizeof(Record)%sizeof(uint32_t)==0u);
    std::array<uint32_t,sizeof(Record)/sizeof(uint32_t)> words{};
    std::memcpy(words.data(),&record,sizeof record);
    return words;
}
inline Json config_value(const DynamicPrintConfig& config)
{
    Json options=Json::array(); auto keys=config.keys(); std::sort(keys.begin(),keys.end());
    for (const auto& key:keys) {
        const auto* option=config.option(key); require(option!=nullptr,"full config contains a missing option");
        options.push_back({{"key",key},{"config_option_type",uint32_t(option->type())},{"serialized",option->serialize()}});
    }
    return options;
}
inline Json precision_value(const PaintPrecisionContract& p)
{
    Vec4f floats(p.epsilon_abs,p.quality_divisor,p.coverage_commit_threshold,p.coverage_tie_epsilon);
    return {{"contract_version",p.contract_version},{"float_fields_f32_bits",f32_bits(floats)},
        {"float_field_order",{"epsilon_abs","quality_divisor","coverage_commit_threshold","coverage_tie_epsilon"}},
        {"max_lod",p.max_lod},{"max_cells",p.max_cells},{"production_hash",surface_paint_precision_contract_hash(p)}};
}

// This is a pure CPU observation of actual config-derived containers. Its
// pointers/owners are intentionally never serialized as future GUI identities.
inline StrictHeightFrozenContext bed_context(const DynamicPrintConfig& config,Json& observation)
{
    const auto* shape=config.option<ConfigOptionPoints>("printable_area");
    const auto* exclusions=config.option<ConfigOptionPoints>("bed_exclude_area");
    const auto* height=config.option<ConfigOptionFloat>("printable_height");
    const auto* color=config.option<ConfigOptionString>("color_bed_exclude_area");
    const auto* lid=config.option<ConfigOptionFloat>("extruder_clearance_height_to_lid");
    const auto* rod=config.option<ConfigOptionFloat>("extruder_clearance_height_to_rod");
    require(shape && exclusions && height && color && lid && rod,"incomplete actual K2 bed config");
    require(color->value.empty(),"nonempty color exclusion config is outside the frozen CPU domain");
    const BuildVolume bed(shape->values,height->value);
    require(bed.valid() && bed.type()==BuildVolume_Type::Rectangle,"actual bed must be rectangular");
    const auto& box=bed.bounding_volume();
    require(box.min==Vec3d::Zero() && box.max==Vec3d(350.,350.,350.),"selected K2 Plus actual enclosure differs");
    Model empty_model;
    PartPlateList plates(int(box.max.x()),int(box.max.y()),int(box.max.z()),nullptr,&empty_model,ptFFF);
    require(plates.set_shapes(shape->values,exclusions->values,"",float(lid->value),float(rod->value)),
        "actual CPU plate shape unavailable");
    require(plates.get_curr_plate_index()==0 && plates.get_current_plate_origin()==Vec3d::Zero(),
        "only the first actual plate at origin is in the declared domain");
    const auto* plate=plates.get_curr_plate(); require(plate!=nullptr,"actual CPU plate unavailable");
    const auto actual=gpu_paint_i1_observe_bed_exclusions(plates,*plate);
    require(actual.observed && actual.counts_bounded && actual.list_raw_points==actual.plate_raw_points &&
        actual.list_raw_points<=3u && actual.cached_derived_boxes==0u && !actual.cached_color_exclusion_enabled,
        "actual config-derived exclusion descriptor is outside the frozen domain");
    StrictHeightFrozenContext context;
    context.rectangular_bed_world=box;
    context.exclusion_counts=std::array<uint64_t,3>{{actual.list_raw_points,actual.plate_raw_points,actual.cached_derived_boxes}};
    context.color_exclusion_enabled=actual.cached_color_exclusion_enabled;
    // Source-declared conditions, NOT an observation of a future canvas/gizmo.
    context.object_clip_position=0.; context.object_clip_plane_present=false;
    context.volume_clip_inactive=true;
    context.shader_z_f32_bits=std::array<uint32_t,2>{{0xba83126fu,0x7f800000u}};
    observation={{"bed_source","actual_PresetBundle_full_config_BuildVolume_PartPlate_v1"},
        {"bed_type",uint32_t(bed.type())},{"bed_world_min",values(box.min)},{"bed_world_max",values(box.max)},
        {"list_raw_count",actual.list_raw_points},{"plate_raw_count",actual.plate_raw_points},
        {"cached_derived_count",actual.cached_derived_boxes},{"raw_empty",plates.exclude_area_empty() && plate->exclude_area_empty()},
        {"cached_color_enabled",actual.cached_color_exclusion_enabled},{"color_config_empty",color->value.empty()},
        {"clip_provenance","predeclared_source_condition"},{"observed_GUI_clip_available",false},
        {"object_clip_position",0.},{"object_clip_plane_present",false},{"volume_clip_inactive",true},
        {"shader_z_f32_bits",*context.shader_z_f32_bits},{"I1_verified",false}};
    return context;
}

inline void check_pre_K4_config_controls(const DynamicPrintConfig& actual)
{
    const auto rejects=[](DynamicPrintConfig bad) {
        Json discarded; bool rejected=false;
        try { (void)bed_context(bad,discarded); }
        catch(const std::runtime_error&) { rejected=true; }
        require(rejected,"invalid source config must stop before any K4/Camera");
    };
    auto missing=actual; missing.erase("printable_height"); rejects(std::move(missing));
    auto short_bed=actual; short_bed.set_key_value("printable_height",new ConfigOptionFloat(100.)); rejects(std::move(short_bed));
    auto colored=actual; colored.set_key_value("color_bed_exclude_area",new ConfigOptionString("1x1,2x1,2x2,1x2")); rejects(std::move(colored));
    auto nonrect=actual;
    auto* shape=nonrect.option<ConfigOptionPoints>("printable_area");
    shape->values={Vec2d(0.,0.),Vec2d(350.,0.),Vec2d(0.,350.)}; rejects(std::move(nonrect));
    auto excluded=actual;
    excluded.option<ConfigOptionPoints>("bed_exclude_area")->values={Vec2d(1.,1.),Vec2d(2.,1.),Vec2d(2.,2.),Vec2d(1.,2.)};
    rejects(std::move(excluded));
}

struct Writer { fs::path directory; Json pre_input; };
inline void write_result(const StrictHeightForecastPair& pair,void* opaque)
{
    const auto& writer=*static_cast<const Writer*>(opaque);
    require(pair.status==StrictHeightForecastStatus::ConditionalComplete,"only complete conditional output may be serialized");
    Json cases=Json::array();
    for (const auto& c:pair.cases) {
        Json vertices=Json::array(),faces=Json::array(),nodes=Json::array(),height_roots=Json::array();
        for(const auto& v:c.source->its.vertices)vertices.push_back(f32_bits(v));
        for(const auto& f:c.source->its.indices)faces.push_back(values(f));
        const auto& baseline=c.baseline.snapshot();
        for(const auto& n:baseline.nodes)nodes.push_back({n.key.facet_id,n.key.level,n.key.child_path,uint32_t(n.kind),uint32_t(n.state)});
        for(const auto& r:c.segment.height_roots)height_roots.push_back({r.facet_id,r.az,r.bz,r.cz});
        Json descriptors=Json::array(),roots=Json::array(),frontier=Json::array(),signatures=Json::array();
        for(const auto& d:c.wire.segments)descriptors.push_back(u32_words(d));
        for(const auto& r:c.wire.roots)roots.push_back(u32_words(r));
        for(const auto& f:c.wire.initial_frontier)frontier.push_back(u32_words(f));
        for(const auto& s:c.signatures) {
            Json tokens=Json::array(); for(const auto word:s.oracle.token_words)tokens.push_back(word);
            signatures.push_back({{"facet",s.representative_facet},{"multiplicity_K4",s.multiplicity_K4},{"z",s.z},
                {"actual_descriptor_u32x16",u32_words(s.wire_record)},{"oracle_status",uint32_t(s.oracle.status)},
                {"canonical_mixed",s.oracle.canonical_mixed_count},{"raw_refinement_upper",s.oracle.raw_refinement_branches},
                {"visited_cells",s.oracle.visited_cells},{"peak_stack_frames",s.oracle.peak_stack_frames},
                {"root_coverage_mask",s.oracle.root_coverage_mask},{"root_coverage_lower_u16",s.oracle.root_coverage_lower_u16},
                {"root_token",s.oracle.root_token},{"token_words",std::move(tokens)},
                {"accepted_input_verified",false},{"production_work_soundness_verified",false},{"strict_scale_qualified",false}});
        }
        const auto& fp=c.segment.fixed_point; const auto& cov=c.segment.coverage;
        const auto kind=c.kind==StrictHeightTemplate::A?"A":"B";
        const auto source=Json{{"vertices_f32_bits",vertices},{"ordered_indices",faces}};
        const auto source_bytes=source.dump();
        const auto& sample=c.sample;
        cases.push_back({{"template",kind},{"K4_3mf",file_fingerprint(writer.directory/(std::string(kind)+"-K4.3mf"))},
            {"source",source},{"source_fingerprint_algorithm","fnv1a64_json_v1"},{"source_fingerprint",fingerprint(source_bytes)},
            {"cpu_baseline",{{"snapshot_version",baseline.snapshot_version},{"default_state",uint32_t(baseline.default_state)},
                {"node_order",{"facet","level","child_path","kind","state"}},{"nodes",nodes}}},
            {"LT",values(c.LT.matrix())},{"view",values(c.view.matrix())},{"projection",values(c.projection.matrix())},
            {"viewport",{0,0,1535,992}},{"scale",1},{"fit_margin",1.025},{"project_calls",c.project_calls},
            {"pixel",{c.pixel.x(),c.pixel.y()}},{"seed_world",values(c.seed_world)},{"seed_local",values(c.seed_local)},
            {"hit_f32_bits",f32_bits(c.hit)},{"normal_f32_bits",f32_bits(c.normal)},{"q_f32_bits",f32_bits(c.q)},{"hit_facet",c.hit_facet},
            {"selection_min",values(c.selection_box.min)},{"selection_max",values(c.selection_box.max)},
            {"projection_reference_min",values(c.projection_reference_box.min)},{"projection_reference_max",values(c.projection_reference_box.max)},
            {"zoom",c.zoom},{"near",c.near_z},{"far",c.far_z},{"metric_lower",c.metric_lower},{"metric_upper",c.metric_upper},
            {"predicted_world_lower",c.predicted_lower},{"predicted_world_upper",c.predicted_upper},{"precision",precision_value(c.precision)},
            {"sample",{{"mode",uint32_t(sample.mode)},{"cursor_type",uint32_t(sample.cursor_type)},{"p0_f32_bits",f32_bits(sample.p0)},
                {"p1_f32_bits",f32_bits(sample.p1)},{"dir_f32_bits",f32_bits(sample.dir)},{"hit_barycentric_f32_bits",f32_bits(sample.hit_barycentric)},
                {"radius_f32_bits",u32_words(sample.radius)},{"facet_hint",sample.facet_hint},{"seed_cell_id",sample.seed_cell_id},
                {"target",sample.state_value},{"region_present",bool(sample.region)}}},
            {"segment",{{"operation",uint32_t(c.segment.operation)},{"height_roots",height_roots},{"expanded_roots_empty",c.segment.roots.empty()},
                {"fixed_point",{{"quantum_world",fp.quantum_world},{"relation_dimensions",fp.relation_dimensions},{"brush_end_q",fp.brush_end_q},
                    {"inside_radius_q",fp.inside_radius_q},{"outside_radius_q",fp.outside_radius_q},{"precision_edge_limit_q",fp.precision_edge_limit_q},
                    {"coordinate_error_q",fp.coordinate_error_q},{"inside_proof_enabled",fp.inside_proof_enabled},{"max_lod",fp.max_lod}}},
                {"coverage",{{"pattern_version",cov.pattern_version},{"sample_count",cov.sample_count},{"coverage_radius_q",cov.coverage_radius_q},
                    {"categorical_threshold_u16",cov.categorical_threshold_u16}}}}},
            {"wire",{{"abi_version",c.wire.abi_version},{"target_state",c.wire.target_state},{"descriptors_u32x16",descriptors},
                {"roots_u32x16",roots},{"initial_frontier_u32x24",frontier},{"initial_height_facets",c.wire.initial_height_facets},
                {"prefix_payload_hashes",c.wire.prefix_payload_hashes},{"actual_recomputed_prefix_hash",c.wire_prefix_hash}}},
            {"signatures",signatures},{"signature_count",c.signature_count},{"canonical_mixed_K4",c.canonical_mixed_K4},
            {"raw_refinement_upper_K4",c.raw_refinement_upper_K4},{"canonical_mixed_per_component",c.canonical_mixed_per_component},
            {"raw_refinement_upper_per_component",c.raw_refinement_upper_per_component}});
    }
    write_fresh(writer.directory/"conditional-result.json",{{"schema","strict_height_K4_conditional_result_v1"},
        {"status","ConditionalComplete"},{"pre_K4_input",writer.pre_input},{"cases",cases},
        {"signature_cell_visits",pair.signature_cell_visits},{"limits",{{"shared_cells",2000000},{"per_root_nodes",262144},{"per_root_words",1048576}}},
        {"accepted_input_verified",false},{"production_work_soundness_verified",false},{"I1_verified",false},{"N1_verified",false},
        {"strict_scale_qualified",false},{"full",false}});
}

static int run(int argc,char** argv)
{
    require(argc==6 && std::string(argv[1])=="--strict-height-cpu-forecast-v1",
        "explicit mode requires resources, owned seed datadir, fresh K4 directory and fresh pre-K4 receipt");
    const fs::path resources=argv[2],seed=argv[3],output=argv[4],receipt=argv[5];
    require(resources.is_absolute() && seed.is_absolute() && output.is_absolute() && receipt.is_absolute(),"absolute explicit paths required");
    require(wxTheApp==nullptr,"forecaster must not run inside a GUI application");
    require(fs::is_directory(resources/"profiles/Creality") && fs::is_directory(seed/"system/Creality"),"actual repository/seed profiles unavailable");
    require(fs::is_directory(output.parent_path()) && output.parent_path()==receipt.parent_path(),"fresh output and receipt require one existing owned parent");
    require(!fs::exists(output) && !fs::is_symlink(fs::symlink_status(output)) && !fs::exists(receipt) &&
        !fs::is_symlink(fs::symlink_status(receipt)),"forecaster output/receipt must be fresh");
    const auto var=receipt.parent_path()/"var"; require(!fs::exists(var),"fresh owned var directory required");
    require(fs::create_directory(var),"cannot create owned var directory");
    set_resources_dir(resources.string()); set_data_dir(seed.string(),true); set_var_dir(var.string()); set_logging_level(1u);
    Json pre={{"schema","strict_height_pre_K4_inputs_v1"},{"status","input_unavailable"},
        {"resources",resources.generic_string()},{"seed_data",seed.generic_string()},
        {"forecast_calls",0},{"K4_written",false},{"observed_GUI_clip_available",false},
        {"accepted_input_verified",false},{"production_work_soundness_verified",false},{"I1_verified",false},{"N1_verified",false},{"strict_scale_qualified",false}};
    DynamicPrintConfig config; StrictHeightFrozenContext context;
    try {
        const auto seed_file=seed/"Creality.conf"; const auto original=read_bytes(seed_file);
        AppConfig app; app.set_loading_path(seed_file.string()); require(app.load().empty(),"actual seed AppConfig load failed");
        require(app.has("use_perspective_camera") && app.get("use_perspective_camera")=="false","explicit orthographic seed opt-in missing");
        PresetBundle bundle; bundle.setup_directories(); bundle.load_presets(app,ForwardCompatibilitySubstitutionRule::Disable);
        require(bundle.printers.get_selected_preset().name=="Creality K2 Plus 0.4 nozzle" &&
            bundle.prints.get_selected_preset().name=="0.16mm Standard @Creality K2 Plus 0.4 nozzle" &&
            bundle.filament_presets.size()==2u && std::all_of(bundle.filament_presets.begin(),bundle.filament_presets.end(),
                [](const std::string& name){return name=="Hyper PLA @Creality K2 Plus 0.4 nozzle";}),
            "actual selected K2 preset/filament slots differ");
        require(read_bytes(seed_file)==original,"CPU source loading changed the frozen seed configuration");
        config=bundle.full_config();
        const auto* technology=config.option<ConfigOptionEnum<PrinterTechnology>>("printer_technology");
        require(technology && technology->value==ptFFF,"actual selected full configuration must be FFF");
        const auto typed=config_value(config); Json actual_context;
        context=bed_context(config,actual_context);
        check_pre_K4_config_controls(config); // no K4, Camera, ray, q or oracle in these controls
        pre["seed_configuration"]=file_fingerprint(seed_file);
        pre["configuration_source"]="AppConfig::load -> PresetBundle::load_presets -> full_config";
        pre["configuration"]=typed; pre["configuration_fingerprint_algorithm"]="fnv1a64_json_v1";
        pre["configuration_fingerprint"]=fingerprint(typed.dump()); pre["context"]=actual_context;
        pre["selected_machine"]=bundle.printers.get_selected_preset().name;
        pre["selected_process"]=bundle.prints.get_selected_preset().name;
        pre["selected_filaments"]=bundle.filament_presets;
        pre["pre_K4_config_rejection_controls"]={"missing_height","default_100mm_bed","color_exclusion",
            "nonrectangular_bed","complete_derived_exclusion_box"};
        pre["status"]="ready_conditional_inputs_only";
    } catch(const std::exception& error) {
        pre["reason"]=error.what(); write_fresh(receipt,pre); throw;
    }
    write_fresh(receipt,pre); // strictly before creating either K4 source or a Camera
    Writer writer{output,{{"receipt",file_fingerprint(receipt)},{"configuration_fingerprint",pre["configuration_fingerprint"]},
        {"context",pre["context"]}}};
    check_strict_height_cpu_forecaster(output,context,config,write_result,&writer);
    // check_strict_height_cpu_forecaster has already destroyed all charged
    // results and asserted scope.used_bytes == 0 before returning here.
    write_fresh(output/"CPU-controls-complete.json",{{"schema","strict_height_forecaster_controls_v1"},
        {"status","conditional_CPU_controls_completed"},{"conditional_result",file_fingerprint(output/"conditional-result.json")},
        {"result_scope_retired",true},{"forecast_positive_calls",1},{"I1_verified",false},{"strict_scale_qualified",false}});
    return 0;
}
} // namespace strict_height_forecaster_cli
