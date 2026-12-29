// Real application-data integration, deliberately not a Plater/GUI test.
// Parent: CPU annotation and canonical GPU-authority compatibility publication
// -> production full ZIP3MF exporter. Fresh owned child: production ZIP importer
// -> real Print::apply/process/export_gcode. No GL, GPU dispatch or user config.
#include "ApplicationPipelineSupport.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/miniz_extension.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/HierarchyCompatibilityBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityReloadImport.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/LegacyCompactCompile.hpp"
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <tbb/task_arena.h>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <limits>
#include <set>

namespace ApplicationPipeline {
using namespace Slic3r;
using namespace Slic3r::GUI;
using Tree = boost::property_tree::ptree;

Tree read_json(const afs::path& path)
{
    Tree value; boost::property_tree::read_json(path.string(), value); return value;
}
void write_json(const afs::path& path, const Tree& value)
{
    boost::property_tree::write_json(path.string(), value);
    require(afs::file_size(path) != 0u, "empty JSON artifact");
}
void isolate(const afs::path& resources, const afs::path& directory)
{
    require(afs::is_directory(resources), "application pipeline requires actual resource directory");
    afs::create_directories(directory / "application-data");
    afs::create_directories(directory / "var");
    set_resources_dir(resources.string());
    set_data_dir((directory / "application-data").string(), true);
    set_var_dir((directory / "var").string());
    set_logging_level(1u);
}
DynamicPrintConfig fixture_config()
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(2);
    config.set_key_value("filament_diameter", new ConfigOptionFloats{1.75, 1.75});
    config.set_key_value("filament_colour", new ConfigOptionStrings{"#00FF00", "#FF0000"});
    // Native project contract: both logical filaments use physical nozzle1.
    config.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmAutoForSaving));
    config.set_key_value("filament_map", new ConfigOptionInts{1, 1});
    config.set_key_value("filament_map_2", new ConfigOptionInts{0, 0});
    config.set_key_value("filament_type", new ConfigOptionStrings{"PLA", "PLA"});
    config.set_key_value("filament_settings_id", new ConfigOptionStrings{"Pipeline PLA1", "Pipeline PLA2"});
    config.set("single_extruder_multi_material", true);
    config.set("enable_prime_tower", false);
    config.set("layer_height", 0.25);
    config.set("initial_layer_print_height", 0.25);
    config.set("wall_filament", 0);
    config.set("sparse_infill_filament", 0);
    config.set("solid_infill_filament", 0);
    config.set("wall_loops", 2);
    config.set("enable_support", false);
    config.set("elefant_foot_compensation", 0.0);
    config.set("enable_arc_fitting", false);
    config.set("gcode_comments", true);
    config.set("use_relative_e_distances", true);
    config.set_key_value("before_layer_change_gcode", new ConfigOptionString("G92 E0\n"));
    config.set_key_value("machine_start_gcode", new ConfigOptionString(""));
    config.set_key_value("machine_end_gcode", new ConfigOptionString(""));
    config.set_key_value("change_filament_gcode", new ConfigOptionString(""));
    config.set_key_value("filament_start_gcode", new ConfigOptionStrings{"", ""});
    config.set_key_value("filament_end_gcode", new ConfigOptionStrings{"", ""});
    config.normalize_fdm(2);
    return config;
}
Model make_fixture()
{
    Model model;
    auto* object = model.add_object(); object->name = "application-pipeline-painted-cube";
    auto* volume = object->add_volume(make_cube(8., 8., 4.)); volume->name = "two-material-paint";
    // Single-part native projects inherit their base filament from the object;
    // the production importer deliberately removes a redundant part override.
    object->config.set_key_value("extruder", new ConfigOptionInt(1));
    object->add_instance()->set_offset(Vec3d(80., 80., 0.)); object->ensure_on_bed();
    TriangleSelector selector(volume->mesh()); selector.set_edge_limit(0.35f);
    const auto& its = volume->mesh().its;
    for (size_t facet = 0; facet < its.indices.size(); ++facet) {
        const auto& f = its.indices[facet];
        const Vec3f normal = (its.vertices[f[1]]-its.vertices[f[0]]).cross(its.vertices[f[2]]-its.vertices[f[0]]);
        if (normal.x() > 0.f) selector.set_facet(int(facet), EnforcerBlockerType(2));
    }
    // Real public brush traversal creates nontrivial full-red subdivisions,
    // not a fabricated bitstream; the unpainted remainder stays filament1.
    const auto box=volume->mesh().bounding_box(); const Vec3f center=box.center().cast<float>();
    const Vec3f hit(float(box.max.x()), center.y()-1.f, center.z());
    const Vec3f camera(float(box.max.x())+20.f, center.y(), center.z());
    const auto identity=Transform3d::Identity();
    for (int facet=0;facet<int(its.indices.size());++facet) {
        auto cursor=TriangleSelector::SinglePointCursor::cursor_factory(hit,camera,1.1f,
            TriangleSelector::SPHERE,identity,{});
        selector.select_patch(facet,std::move(cursor),EnforcerBlockerType(1),identity,true,0.f,true);
    }
    volume->mmu_segmentation_facets.set(selector);
    require(selector.get_triangles().size()>12u && !volume->mmu_segmentation_facets.empty(),
        "fixture needs actual mixed brush paint");
    return model;
}
void publish_canonical_authority(ModelVolume& volume)
{
    GpuPaintAuthorityReloadImportRequest import;
    import.volume_id=volume.id().id; import.facet_count=uint32_t(volume.mesh().facets_count());
    import.new_epoch_revision={31u,32u,0u,0u}; import.structural_node_budget=2000000u;
    import.max_output_bytes=128u<<20u; import.allow_empty_value=false;
    GpuPaintSparseHierarchyStoreOwner owner; GpuPaintAuthorityReloadImportReport imported;
    require(gpu_paint_import_authority_store_from_annotation(volume.mmu_segmentation_facets.get_data(),
        import,owner,imported)==GpuPaintAuthorityReloadImportStatus::Imported && imported.semantic_equivalence_verified,
        "fixture canonical authority exact import");
    GpuPaintHierarchyCompatibilityOwner compatibility;
    GpuPaintHierarchyCompatibilityPrepareRequest request;
    request.rollout_stage=GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    request.volume_id=volume.id().id; request.revision=owner.store.revision(); request.store_identity=owner.store.identity();
    request.source_annotation_timestamp=volume.mmu_segmentation_facets.timestamp();
    request.structural_store_published=true; request.has_pending_work=false;
    request.require_live_selector_repair=false; request.prefer_streamed_plan=true;
    request.budget=SurfacePaintCompatibilityBudget::unlimited();
    require(gpu_paint_hierarchy_compatibility_mesh_hash(volume.mesh(),request.mesh_hash),"canonical source mesh proof");
    GpuPaintHierarchyCompatibilityCandidate candidate; GpuPaintHierarchyCompatibilityReport report;
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(compatibility,owner.store,volume.mesh(),request,
        candidate,report)==GpuPaintHierarchyCompatibilityStatus::Prepared,"real canonical compatibility prepare");
    require(gpu_paint_publish_hierarchy_compatibility_candidate(compatibility,candidate,owner.store,volume.mesh(),
        volume.mmu_segmentation_facets,nullptr,report)==GpuPaintHierarchyCompatibilityStatus::Published,
        "real canonical authority publication into Model annotation");
}
void hash_word(uint64_t& hash, uint64_t value)
{
    for (unsigned i=0;i<8u;++i) {hash^=(value>>(i*8u))&255u; hash*=1099511628211ull;}
}
Tree model_proof(const Model& model)
{
    require(model.objects.size()==1u && model.objects.front()->volumes.size()==1u &&
        model.objects.front()->instances.size()==1u,"persisted object/volume/instance structure");
    const auto* object=model.objects.front(); const auto* volume=object->volumes.front();
    const auto transform=object->instances.front()->get_matrix()*volume->get_matrix();
    uint64_t geometry=14695981039346656037ull, annotation=0u;
    for (const auto& face:volume->mesh().its.indices) for (int c=0;c<3;++c) {
        const Vec3d p=transform*volume->mesh().its.vertices[face[c]].cast<double>();
        for (int axis=0;axis<3;++axis) hash_word(geometry,uint64_t(std::llround(p[axis]*1000000.)));
    }
    const auto& annotation_data=volume->mmu_segmentation_facets.get_data();
    require(gpu_paint_authority_annotation_token(annotation_data,annotation),"annotation proof");
    Tree result;result.put("geometry_world_quantized_fnv1a64",geometry);result.put("annotation_token",annotation);
    // This is the actual small persisted annotation, compiled afresh in parent
    // and owned loader child. No GL draw, Model mutation or cached proof reuse.
    constexpr uint64_t compact_quota=16ull<<20u;
    require(volume->mesh().facets_count()<=std::numeric_limits<uint32_t>::max(),"cold proof source root range");
    std::atomic<bool> cancelled{false};
    SurfacePaintHostMemoryScope compact_memory(compact_quota);
    {
        SurfacePaintHostVector<uint32_t> roots,groups;
        GpuPaintLegacyCompactCompileReport compiled;
        const bool complete=gpu_paint_compile_legacy_compact(annotation_data,
            uint32_t(volume->mesh().facets_count()),cancelled,compact_quota,compact_quota,compiled,roots,groups);
        require(complete,std::string("actual saved annotation cold compile: ")+compiled.failure_reason);
        require(roots.size()==volume->mesh().facets_count() && groups.size()%4u==0u &&
            compiled.planned_groups>0u && !groups.empty() && compiled.max_material==2u,
            "actual mixed two-material annotation requires complete cold roots/groups");
        // Domain + vector lengths are u64 LE; every actual token is exactly
        // u32 LE in original vector order. Include every root and shared word.
        uint64_t words=14695981039346656037ull;
        hash_word(words,0x4c43435f55333231ull); // LCC_U321: fixed typed-word digest version.
        const auto append=[&](const SurfacePaintHostVector<uint32_t>& values) {
            hash_word(words,uint64_t(values.size()));
            for(uint32_t word:values)for(unsigned byte=0u;byte<4u;++byte) {
                words^=(word>>(byte*8u))&255u;words*=1099511628211ull;
            }
        };
        append(roots);append(groups);
        result.put("cold_compact.schema","legacy_compact_words_u32le_v1");
        result.put("cold_compact.raw_G",compiled.planned_groups);
        result.put("cold_compact.actual_S",groups.size()/4u);
        result.put("cold_compact.root_words",roots.size());result.put("cold_compact.group_words",groups.size());
        result.put("cold_compact.typed_words_fnv1a64",words);
        result.put("cold_compact.max_material",compiled.max_material);
        result.put("cold_compact.host_quota_bytes",compact_quota);
    } // Both fresh charged vectors retire inside their own private scope.
    require(compact_memory.valid && compact_memory.used_bytes==0u,"cold proof output quota retirement");
    result.put("source_facets",volume->mesh().facets_count());result.put("source_vertices",volume->mesh().its.vertices.size());
    result.put("object_name",object->name);result.put("volume_name",volume->name);
    result.put("effective_base_filament",volume->extruder_id());
    require(volume->is_mm_painted(),"paint must remain present");return result;
}
void same_model(const Tree& expected,const Tree& actual)
{
    for (const auto* key:{"geometry_world_quantized_fnv1a64","annotation_token","source_facets","source_vertices","object_name","volume_name","effective_base_filament",
            "cold_compact.schema","cold_compact.raw_G","cold_compact.actual_S","cold_compact.root_words",
            "cold_compact.group_words","cold_compact.typed_words_fnv1a64","cold_compact.max_material","cold_compact.host_quota_bytes"})
        require(expected.get<std::string>(key)==actual.get<std::string>(key),std::string("persisted Model mismatch: ")+key);
}
void inspect_zip(const afs::path& path)
{
    mz_zip_archive archive{};require(open_zip_reader(&archive,path.string()),"actual ZIP3MF reader");
    try {
        for (const auto* member:{"[Content_Types].xml","_rels/.rels","3D/3dmodel.model",
                "Metadata/model_settings.config","Metadata/project_settings.config"}) {
            const int index=mz_zip_reader_locate_file(&archive,member,nullptr,0);
            require(index>=0,std::string("3MF missing actual ZIP member ")+member);
            size_t size=0;void* bytes=mz_zip_reader_extract_to_heap(&archive,mz_uint(index),&size,0);
            const bool valid=bytes!=nullptr && size>0u;
            if(bytes)mz_free(bytes);
            require(valid,std::string("ZIP member CRC/decompression failed: ")+member);
        }
    } catch (...) {close_zip_reader(&archive);throw;}
    require(close_zip_reader(&archive),"close actual ZIP3MF reader");
}
void save_case(const afs::path& directory,bool canonical)
{
    afs::create_directories(directory);auto model=make_fixture();auto config=fixture_config();
    if(canonical)publish_canonical_authority(*model.objects.front()->volumes.front());
    const auto before=model_proof(model);const auto path=directory/"painted-project.3mf";
    std::set<std::pair<int,int>> objects{{0,0}};PlateData plate(0,objects,false);
    StoreParams params;const auto filename=path.string();params.path=filename.c_str();params.model=&model;
    params.config=&config;params.plate_data_list={&plate};params.strategy=SaveStrategy::Zip64|SaveStrategy::Silence;
    require(store_bbs_3mf(params),"production full3MF ZIP exporter failed");
    require(afs::file_size(path)>1024u,"exported ZIP3MF unexpectedly empty");inspect_zip(path);
    same_model(before,model_proof(model));
    Tree expected=before;expected.put("parent_pid",pid());expected.put("archive_fnv1a64",file_hash(path));
    expected.put("origin",canonical?"canonical_authority_compatibility_publication":"actual_cpu_selector");
    write_json(directory/"expected-model.json",expected);
}
struct ImportedExtras {
    PlateDataPtrs plates;std::vector<Preset*> presets;
    ~ImportedExtras(){release_PlateData_list(plates);for(auto* p:presets)delete p;}
};
std::set<unsigned> gcode_extruding_tools(const afs::path& path)
{
    std::ifstream input(path);require(bool(input),"actual exported GCode missing");
    bool relative=false;double prior_e=0.,x=0.,y=0.;unsigned tool=0;std::set<unsigned> used;std::string line;
    while(std::getline(input,line)) {
        if(auto at=line.find(';');at!=std::string::npos)line.resize(at);
        std::istringstream row(line);std::string command;row>>command;
        if(command=="M82")relative=false;else if(command=="M83")relative=true;
        else if(command.size()>1 && command[0]=='T' && std::isdigit(static_cast<unsigned char>(command[1]))) {
            tool=unsigned(std::stoul(command.substr(1)));prior_e=0.;
        } else if(command=="G92" || command=="G0" || command=="G1") {
            std::string token;std::optional<double> extrusion;double next_x=x,next_y=y;
            while(row>>token)if(token.size()>1) {
                if(token[0]=='E')extrusion=std::stod(token.substr(1));
                else if(token[0]=='X')next_x=std::stod(token.substr(1));
                else if(token[0]=='Y')next_y=std::stod(token.substr(1));
            }
            if(extrusion) {
                const double delta=relative?*extrusion:*extrusion-prior_e;
                // A stationary unretraction or purge is not proof of a printed
                // material path. Require positive E and actual XY movement.
                if(command!="G92" && delta>1e-6 && std::hypot(next_x-x,next_y-y)>1e-6)used.insert(tool);
                prior_e=*extrusion;
            }
            x=next_x;y=next_y;
        }
    }
    require(input.eof(),"actual GCode read failed");
    return used;
}
Tree slice_loaded_model(Model& model,DynamicPrintConfig& config,const afs::path& directory)
{
    // Only this real process() call uses a single-slot arena. The global worker
    // pool stays enabled for the real GCode producer/consumer export pipeline.
    // Default parallel painted-line ordering varies for the same saved input;
    // see application-repeatability-v1. Parallel determinism is outside scope.
    const auto checkpoint=[](const char* stage){
        std::cerr<<"APPLICATION_PIPELINE_STAGE "<<stage<<" pid="<<pid()<<'\n'<<std::flush;
    };
    Print print;for(auto* object:model.objects)print.auto_assign_extruders(object);
    checkpoint("apply_before");print.apply(model,config);checkpoint("apply_after");
    const auto validation=print.validate();
    require(validation.string.empty(),"actual slicing preflight: "+validation.string);
    print.set_status_silent();checkpoint("process_before");
    tbb::task_arena slice_arena(1);
    slice_arena.execute([&]{
        require(tbb::this_task_arena::max_concurrency()==1,"actual process arena concurrency differs from fixture");
        print.process();
    });
    checkpoint("process_after");
    require(print.objects().size()==1u,"actual PrintObject missing");
    const auto* object=print.objects().front();
    require(object->is_step_done(posSlice) && object->layer_count()==16u,
        "actual4mm fixture slice layers were not completed");
    Tree result,entries;std::map<int,double> totals;
    result.put("slicing_process_arena_concurrency",1u);
    result.put("slicing_scheduler_scope","test-only task_arena=1 for real Print::process; apply/export retain global workers");
    result.put("parallel_determinism_coverage",false);
    for(const auto* layer:object->layers()) {
        std::map<int,double> per_material;double total=0.;
        for(const auto* region:layer->regions()) {
            double area=0.;for(const auto& surface:region->slices.surfaces)area+=surface.area()*SCALING_FACTOR*SCALING_FACTOR;
            if(area<=1e-8)continue;
            const int material=region->region().config().wall_filament.value;
            require(material==1 || material==2,"unexpected painted slicing material");
            per_material[material]+=area;totals[material]+=area;total+=area;
        }
        require(total>50. && total<70.,"actual layer coverage differs from8x8mm cube");
        for(const auto& material:per_material) {
            Tree entry;entry.put("z_micrometres",std::llround(layer->print_z*1000.));
            entry.put("material",material.first);entry.put("area_square_micrometres",std::llround(material.second*1000000.));
            entries.push_back({"",entry});
        }
    }
    require(totals[1]>1. && totals[2]>1.,"real sliced paint must produce positive regions for both filaments");
    result.put("layers",object->layer_count());result.add_child("layer_material_regions",entries);
    const auto gcode=directory/"sliced.gcode";GCodeProcessorResult processed;
    checkpoint("gcode_before");
    print.export_gcode(gcode.string(), &processed);
    print.wait_for_gcode_write();
    checkpoint("gcode_after");
    require(print.finished() && afs::is_regular_file(gcode) && afs::file_size(gcode)>1024u,
        "actual GCode export did not finish");
    const auto tools=gcode_extruding_tools(gcode);
    require(tools.count(0u) && tools.count(1u),"actual exported GCode must extrude both painted toolsT0/T1");
    result.put("gcode_bytes",afs::file_size(gcode));result.put("gcode_fnv1a64",file_hash(gcode));
    result.put("extruding_T0",true);result.put("extruding_T1",true);return result;
}
int child(const afs::path& resources,const afs::path& directory)
{
    std::ofstream log(directory/"child.log",std::ios::app);std::streambuf* previous=std::cerr.rdbuf(log.rdbuf());
    try {
        isolate(resources,directory);const auto expected=read_json(directory/"expected-model.json");
        require(expected.get<uint64_t>("parent_pid")!=pid(),"reload must use an actual new process");
        const auto archive=directory/"painted-project.3mf";
        require(file_hash(archive)==expected.get<uint64_t>("archive_fnv1a64"),"archive changed before child load");inspect_zip(archive);
        Model model;auto config=DynamicPrintConfig::full_print_config();ImportedExtras extras;
        ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
        bool native=false;Semver version;
        require(load_bbs_3mf(archive.string().c_str(),&config,&substitutions,&model,&extras.plates,&extras.presets,
            &native,&version,nullptr,LoadStrategy::LoadModel|LoadStrategy::LoadConfig|LoadStrategy::Silence),
            "production complete ZIP3MF child importer failed");
        const auto loaded_proof=model_proof(model);
        same_model(expected,loaded_proof);
        require(config.opt_float("layer_height")==0.25 && config.opt_float("initial_layer_print_height")==0.25 &&
            config.opt_int("wall_filament")==0 && config.opt_int("sparse_infill_filament")==0 &&
            config.opt_int("solid_infill_filament")==0 && config.opt_bool("use_relative_e_distances") &&
            config.opt_string("before_layer_change_gcode")=="G92 E0\n",
            "persisted modern project slicing configuration was not loaded exactly");
        const auto* colors=config.option<ConfigOptionStrings>("filament_colour");
        require(colors && colors->values==std::vector<std::string>({"#00FF00","#FF0000"}),
            "persisted two-filament project palette changed");
        // Real post-load CPU consumer. It must admit and preserve the exported
        // canonical authority annotation without requiring a live GPU registry.
        auto* volume=model.objects.front()->volumes.front();
        require(volume->extruder_id()==1,"persisted effective object-following base material1 was not retained");
        TriangleSelector cpu(volume->mesh());
        cpu.deserialize(volume->mmu_segmentation_facets.get_data(),true);
        require(cpu.serialize()==volume->mmu_segmentation_facets.get_data(),"loaded annotation is not CPU-compatible");
        auto result=slice_loaded_model(model,config,directory);
        result.add_child("loaded_model_proof",loaded_proof);
        require(file_hash(archive)==expected.get<uint64_t>("archive_fnv1a64"),"child import/slice mutated the saved archive");
        result.put("child_pid",pid());result.put("parent_pid",expected.get<uint64_t>("parent_pid"));
        result.put("archive_fnv1a64",file_hash(archive));result.put("origin",expected.get<std::string>("origin"));
        result.put("actual_gpu_dispatch",false);result.put("actual_print_process",true);result.put("full_3mf_loaded",true);
        write_json(directory/"child-result.json",result);
        std::cerr.rdbuf(previous);return 0;
    } catch(const std::exception& error) {
        log<<"APPLICATION_PIPELINE_CHILD_FAILURE "<<error.what()<<'\n';log.flush();std::cerr.rdbuf(previous);return 1;
    }
}
void verify_child(const afs::path& executable,const afs::path& resources,const afs::path& directory)
{
    uint64_t launched=0;
    try {launched=run_child(executable,{afs::path("--application-pipeline-child"),resources,directory});}
    catch(const std::exception& error){throw std::runtime_error(std::string(error.what())+"\n"+tail(directory/"child.log"));}
    const auto result=read_json(directory/"child-result.json");
    require(result.get<uint64_t>("child_pid")==launched && launched!=pid() &&
        result.get<uint64_t>("parent_pid")==pid(),"fresh child PID proof mismatch");
    require(result.get<bool>("actual_print_process") && result.get<bool>("full_3mf_loaded"),"missing real pipeline child completion");
    same_model(read_json(directory/"expected-model.json"),result.get_child("loaded_model_proof"));
    require(result.get<unsigned>("slicing_process_arena_concurrency")==1u &&
        !result.get<bool>("parallel_determinism_coverage"),"child slicing scheduling scope mismatch");
}
void compare_slices(const afs::path& cpu,const afs::path& canonical)
{
    const auto a=read_json(cpu/"child-result.json"),b=read_json(canonical/"child-result.json");
    require(a.get<size_t>("layers")==b.get<size_t>("layers"),"CPU/canonical persisted slice layer count differs");
    const auto& left=a.get_child("layer_material_regions");const auto& right=b.get_child("layer_material_regions");
    require(left.size()==right.size(),"CPU/canonical persisted material region count differs");
    auto other=right.begin();
    for(const auto& item:left) {
        for(const auto* field:{"z_micrometres","material","area_square_micrometres"})
            require(item.second.get<int64_t>(field)==other->second.get<int64_t>(field),
                std::string("CPU/canonical actual slice material semantics differ: ")+field);
        ++other;
    }
    require(a.get<bool>("extruding_T0") && a.get<bool>("extruding_T1") &&
        b.get<bool>("extruding_T0") && b.get<bool>("extruding_T1"),"paint lost during actual GCode export");
}
} // namespace ApplicationPipeline

int main(int argc,char** argv)
{
    using namespace ApplicationPipeline;
    try {
        if(argc==4 && std::string(argv[1])=="--application-pipeline-child")return child(afs::absolute(argv[2]),afs::absolute(argv[3]));
        require(argc==4 && std::string(argv[2])=="--metrics","usage: application_pipeline RESOURCES --metrics OUTPUT.json");
        const auto resources=afs::absolute(argv[1]);const auto output=afs::absolute(argv[3]);
        afs::create_directories(output.parent_path());
        const auto directory=output.parent_path()/(output.stem().string()+"-artifacts-"+std::to_string(pid())+"-"+
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        require(afs::create_directory(directory),"application pipeline needs a new isolated artifact directory");
        isolate(resources,directory);const auto executable=afs::canonical(afs::absolute(argv[0]));
        const auto cpu=directory/"cpu",canonical=directory/"canonical";
        GpuPaintTest::RegressionMetrics metrics("gpu_paint_application_pipeline",
            "Real full ZIP3MF save -> actual new process full load -> real Print::process and GCode export; "
            "CPU Selector versus canonical GPU-authority compatibility publication, exact persisted Model and "
            "layer-material semantics. Test-only task_arena=1 for real Print::process; apply/export retain global workers. "
            "parallel slicing determinism is not covered. No GPU dispatch, Plater, GUI events or application Undo serializer. "
            "Fresh isolated data directories; application resources only read; artifacts retained.");
        metrics.run("cpu_annotation_full_zip3mf_export",[&](auto& sample){save_case(cpu,false);sample.sample("cpu_full_zip_saved");});
        metrics.run("canonical_authority_full_zip3mf_export",[&](auto& sample){save_case(canonical,true);sample.sample("canonical_full_zip_saved");});
        metrics.run("fresh_process_load_cpu_project_and_actual_slice",[&](auto& sample){verify_child(executable,resources,cpu);sample.sample("cpu_child_real_slice_complete");});
        metrics.run("fresh_process_load_canonical_project_and_actual_slice",[&](auto& sample){verify_child(executable,resources,canonical);sample.sample("canonical_child_real_slice_complete");});
        metrics.run("persisted_cpu_canonical_slice_material_parity",[&](auto& sample){compare_slices(cpu,canonical);sample.sample("real_slice_material_semantics_equal");});
        metrics.write(output);std::cout<<"ApplicationPipeline artifacts="<<directory.string()<<'\n';
        return metrics.passed()?0:1;
    } catch(const std::exception& error) {std::cerr<<"ApplicationPipeline: "<<error.what()<<'\n';return 1;}
}
