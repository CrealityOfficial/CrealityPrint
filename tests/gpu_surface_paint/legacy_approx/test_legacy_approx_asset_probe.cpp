// Optional test-only preprocessing diagnostic. Original input is never saved.
#include "libslic3r/SurfacePaint/SurfacePaintLegacyApprox.hpp"
#include "LargeLegacyAnnotation.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityReloadImport.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityEntryImport.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include <boost/nowide/convert.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <chrono>
#include <thread>

using namespace Slic3r;
using namespace Slic3r::GUI;
using Json = nlohmann::json;
namespace afs = std::filesystem;
#include "LegacyConversionHistorySelftest.ipp"
namespace {
void require(bool value, const char* why) { if (!value) throw std::runtime_error(why); }
struct Extras {
    PlateDataPtrs plates;
    std::vector<Preset*> presets;
    ~Extras() { release_PlateData_list(plates); for (auto* p : presets) delete p; }
};
Json import_report(const TriangleSelector::TriangleSplittingData& data, const ModelVolume& volume, bool allow_empty=false, uint64_t max_nodes=SurfacePaintLegacyApprox::Options{}.max_nodes)
{
    GpuPaintAuthorityReloadImportRequest request;
    request.allow_empty_value = allow_empty;
    request.volume_id = volume.id().id;
    request.facet_count = uint32_t(volume.mesh().facets_count());
    request.new_epoch_revision = {1u, 1u, 1u, 0u};
    request.structural_node_budget = size_t(max_nodes);
    request.max_output_bytes = kGpuPaintEntryTaskCap;
    GpuPaintSparseHierarchyStoreOwner owner;
    GpuPaintAuthorityReloadImportReport report;
    const auto status = gpu_paint_import_authority_store_from_annotation(data, request, owner, report);
    return { {"status", gpu_paint_authority_reload_import_status_name(status)},
        {"accepted", status == GpuPaintAuthorityReloadImportStatus::Imported},
        {"explicit_empty_value_allowed",allow_empty},
        {"failure", gpu_paint_entry_failure_name(report.failure)},
        {"completed_roots", report.completed_root_count},
        {"source_nodes", report.legacy_source_node_count},
        {"private_peak_bytes", report.private_peak_bytes}, {"private_live_bytes", report.private_live_bytes},
        {"explicit_nodes", report.explicit_node_count},
        {"semantic_equivalence_verified", report.semantic_equivalence_verified},
        {"scope", "Production importer compares only this supplied annotation; converted acceptance does not prove original equivalence"} };
}
Json metrics_json(const SurfacePaintLegacyApprox::Metrics& m)
{
    return {{"source_nodes",m.source_nodes},{"output_nodes",m.output_nodes},
        {"exact_nodes",m.exact_nodes},{"approximate_nodes",m.approximate_nodes},
        {"exact_roots",m.exact_roots},{"approximate_roots",m.approximate_roots},
        {"peak_scratch_bytes",m.peak_scratch_bytes},{"elapsed_ms",m.elapsed_ms},
        {"max_depth",m.max_depth},{"max_approx_cell_mm",m.max_approx_cell_mm},
        {"mismatch_mm2",m.mismatch_mm2},{"per_state_loss_mm2",m.per_state_loss_mm2},
        {"numeric_qualification",m.numeric_qualification}};
}

int entry_selftest()
{
    auto& ledger = surface_paint_host_memory();
    const auto initial = ledger.stats();
    struct RestoreLimit { uint64_t bytes; ~RestoreLimit() { surface_paint_host_memory().set_limit(bytes); } } restore{initial.limit_bytes};
    const auto annotation = [](const char* hex) {
        TriangleSelector::TriangleSplittingData data;
        data.triangles_to_split.emplace_back(0, 0);
        const std::string text(hex);
        for (auto it = text.rbegin(); it != text.rend(); ++it) {
            const unsigned n = *it <= '9' ? unsigned(*it - '0') : unsigned(*it - 'A' + 10);
            for (unsigned bit = 0; bit < 4; ++bit) data.bitstream.push_back((n & (1u << bit)) != 0u);
        }
        data.update_used_states(0u);
        return data;
    };
    indexed_triangle_set its;
    its.vertices = {Vec3f(1, 0, 0), Vec3f(0, 1, 0), Vec3f(0, 0, 0)};
    its.indices.emplace_back(0, 1, 2);
    const std::shared_ptr<const TriangleMesh> mesh = std::make_shared<TriangleMesh>(its);
    const auto source = annotation("841"), backup = source, exact = annotation("4");
    GpuPaintAuthorityModelVolumeKey key;
    key.project_identity = 101; key.object_id = 102; key.volume_id = 103; key.mesh_hash = 104;
    SurfacePaintRevision revision{1, 1, 1, 0};
    uint64_t token = 0;
    require(gpu_paint_authority_annotation_token(source, token), "source token required");
    const auto wait = [&](GpuPaintAuthorityEntryImport& task, const TriangleSelector::TriangleSplittingData& input) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!task.advance(input)) {
            require(std::chrono::steady_clock::now() < deadline, "CPU entry task did not complete within 20 seconds");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    {
        auto task = std::make_unique<GpuPaintAuthorityEntryImport>(key, revision, 42, token, mesh, Transform3d::Identity());
        require(task->is_legacy_conversion() && task->matches(key, revision, 42), "conversion task source binding missing");
        auto scaled = Transform3d::Identity(); scaled.linear()(0, 0) = 2;
        require(task->conversion_source_matches(mesh, Transform3d::Identity()) && !task->conversion_source_matches(mesh, scaled) &&
            !task->conversion_source_matches(std::make_shared<TriangleMesh>(its), Transform3d::Identity()),
            "conversion source must bind mesh owner and physical metric");
        task->advance(source);
        GpuPaintAuthorityReloadImportRequest strict_request;
        strict_request.volume_id = key.volume_id; strict_request.facet_count = 1;
        strict_request.new_epoch_revision = revision;
        strict_request.structural_node_budget = size_t(SurfacePaintLegacyApprox::Options{}.max_nodes);
        uint64_t exact_token = 0;
        require(gpu_paint_authority_annotation_token(exact, exact_token), "exact source token required");
        auto waiter = std::make_unique<GpuPaintAuthorityEntryImport>(key, strict_request, 43, exact_token);
        require(!waiter->advance(exact) && waiter->completed_roots() == 0,
            "conversion must occupy the same global producer lane as strict import");
        GpuPaintAuthorityEntryImport cancelled_waiter(key, strict_request, 43, exact_token);
        cancelled_waiter.cancel();
        require(cancelled_waiter.advance(exact), "cancelled unstarted task must not wait for an occupied worker lane");
        wait(*task, source);
        auto converted = task->take_conversion();
        require(bool(converted) && converted.metrics.approximate_roots == 1 && converted.metrics.mismatch_mm2 > 0 && source == backup,
            "entry conversion must return strictly validated new value without mutating original");
        task.reset();
        wait(*waiter, exact);
        GpuPaintSparseHierarchyStoreOwner owner;
        GpuPaintAuthorityReloadImportReport report;
        waiter->take(owner, report);
        require(report.status == GpuPaintAuthorityReloadImportStatus::Imported && owner.initialized,
            "strict import must resume normally after conversion lane retirement");
    }
    {
        GpuPaintAuthorityEntryImport cancelled(key, revision, 42, token, mesh, Transform3d::Identity());
        cancelled.cancel();
        wait(cancelled, source);
        const auto result = cancelled.take_conversion();
        require(!result && !result.annotation && result.failure == SurfacePaintLegacyApprox::Failure::Cancelled,
            "cancelled conversion must not publish a candidate");
    }
    {
        GpuPaintAuthorityEntryImport cancelled(key, revision, 42, token, mesh, Transform3d::Identity());
        wait(cancelled, source);
        cancelled.cancel();
        const auto result = cancelled.take_conversion();
        require(!result && !result.annotation && result.failure == SurfacePaintLegacyApprox::Failure::Cancelled,
            "cancellation after worker completion must still discard unadopted candidate");
    }
    {
        auto large_mesh = its;
        large_mesh.indices.resize(7, large_mesh.indices.front());
        const auto large_source = legacy_conversion_test::large_annotation(), original = large_source;
        uint64_t large_token = 0;
        require(gpu_paint_authority_annotation_token(large_source, large_token), "large source token required");
        GpuPaintAuthorityEntryImport task(key, revision, 44, large_token,
            std::make_shared<TriangleMesh>(large_mesh), Transform3d::Identity());
        wait(task, large_source);
        const auto converted = task.take_conversion();
        require(converted && converted.metrics.source_nodes > 2'000'000 &&
            converted.metrics.output_nodes > 2'000'000 && large_source == original,
            "production entry and strict validation must admit conversion above the old node ceiling");
    }
    {
        auto large_mesh = its; large_mesh.indices.resize(7, large_mesh.indices.front());
        const auto large = legacy_conversion_test::large_annotation();
        uint64_t large_token = 0;
        require(gpu_paint_authority_annotation_token(large, large_token), "validation cancellation token unavailable");
        GpuPaintAuthorityEntryImport task(key, revision, 45, large_token,
            std::make_shared<TriangleMesh>(large_mesh), Transform3d::Identity());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!task.validating_conversion() && !task.advance(large)) {
            require(std::chrono::steady_clock::now() < deadline, "validation stage never became observable");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(task.validating_conversion(), "conversion skipped separately reported exact validation");
        task.cancel(); wait(task, large);
        const auto cancelled = task.take_conversion();
        require(!cancelled && !cancelled.annotation && cancelled.failure == SurfacePaintLegacyApprox::Failure::Cancelled,
            "validation cancellation exposed a converted candidate");
    }
    for (const bool cancel : {false, true}) {
        GpuPaintAuthorityEntryImport task(key, revision, 46, token, mesh,
            uint32_t(EnforcerBlockerType::ExtruderMax), 8ull << 30);
        require(task.is_cpu_recovery(), "CPU recovery did not select the exact legacy worker");
        task.advance(source);
        if (cancel) task.cancel();
        wait(task, source);
        const auto prepared = task.take_cpu_selector();
        require(cancel ? !prepared : prepared && !prepared->source_geometry_deferred() &&
            !prepared->has_deferred_state() && prepared->serialize() == source,
            "CPU recovery failed exact painting preservation or cancellation");
        require(source == backup, "CPU recovery changed the source annotation");
    }
    {
        const char* reason = nullptr;
        auto prepared = gpu_paint_prepare_legacy_conversion_selector(mesh, source,
            uint32_t(EnforcerBlockerType::ExtruderMax), reason, 8ull << 30, true);
        require(bool(prepared), "exact selector ownership fixture must prepare");
        const auto weak = std::weak_ptr<TriangleSelector>(prepared);
        std::unique_ptr<TriangleSelectorGUI> live = std::make_unique<TriangleSelectorPatch>(*mesh,
            std::vector<ColorRGBA>{}, 0.2f, TriangleSelector::SourceGeometryMode::DeferredGpuEntry);
        require(gpu_paint_install_legacy_conversion_selector(live, mesh, std::move(prepared)) &&
            weak.expired() && live->serialize() == source,
            "installed CPU selector must retain its allocation reservation without retaining the redundant prepared geometry");
    }
    legacy_conversion_history_test::run(source, *mesh);
    const auto cleanup_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (ledger.stats().used_bytes != initial.used_bytes && std::chrono::steady_clock::now() < cleanup_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    require(ledger.stats().used_bytes == initial.used_bytes && source == backup,
        "all CPU entry tasks must release their input, output and validation owners");
    std::cout << "legacy conversion entry selftests passed\n";
    return 0;
}

int run(const std::vector<std::string>& args)
{
    if (args.size() == 2 && args[1] == "--entry-selftest") return entry_selftest();
    if (args.size()<5 || args.size()>8) {
        std::cerr << "Usage: asset_probe resources original.3mf converted.3mf report.json [tolerance_mm [max_nodes [max_time_ms]]]\n";
        return 2;
    }
    const auto input=afs::absolute(afs::u8path(args[2]));
    const auto output=afs::absolute(afs::u8path(args[3]));
    const auto report_path=afs::absolute(afs::u8path(args[4]));
    require(input!=output && !afs::exists(output),"Output must be a fresh path distinct from original");
    require(!boost::iequals(afs::weakly_canonical(output).u8string(), afs::weakly_canonical(report_path).u8string()),"Converted and report paths must differ");
    require(!afs::exists(afs::u8path(output.u8string()+".tmp")),"Exporter sibling temp path must be fresh");
    require(!afs::exists(report_path),"Report path must be fresh");
    afs::create_directories(output.parent_path());
    afs::create_directories(report_path.parent_path());
    set_resources_dir(args[1]);
    set_data_dir((output.parent_path()/"probe-data").u8string(),true);
    set_var_dir((output.parent_path()/"probe-var").u8string());
    Json report={{"status","failed"},{"original",input.u8string()},
        {"converted",output.u8string()},{"scope","Production converter and staged 3MF roundtrip; GUI confirmation is not exercised"},
        {"original_file_preserved",true},{"actual_gui",false},{"actual_gpu",false},
        {"acceptance_complete",false},{"volumes",Json::array()}};
    int exit_code=1;
    try {
        Model model; Extras extras; DynamicPrintConfig config;
        ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
        bool native=false; Semver version;
        const auto input_name=input.u8string();
        require(load_bbs_3mf(input_name.c_str(),&config,&substitutions,&model,&extras.plates,
            &extras.presets,&native,&version,nullptr,
            LoadStrategy::LoadModel|LoadStrategy::LoadConfig|LoadStrategy::Silence),"Production load failed");
        require(!model.objects.empty(),"No objects loaded");
        SurfacePaintLegacyApprox::Options options;
        if(args.size()>=6) options.tolerance_mm=std::stod(args[5]);
        if(args.size()>=7) options.max_nodes=std::stoull(args[6]);
        if(args.size()>=8) options.max_time_ms=std::stoull(args[7]);
        // Exercise the same finite budgets as automatic production entry.
        report["tolerance_mm"]=options.tolerance_mm;
        report["options"]={{"max_nodes",options.max_nodes},{"max_depth",options.max_depth},
            {"max_scratch_bytes",options.max_scratch_bytes},{"max_time_ms",options.max_time_ms}};
        size_t painted=0;
        for(size_t oi=0;oi<model.objects.size();++oi) {
            auto* object=model.objects[oi];
            for(size_t vi=0;vi<object->volumes.size();++vi) {
                auto* volume=object->volumes[vi];
                if(!volume->is_model_part() || !volume->is_mm_painted()) continue;
                const auto original=volume->mmu_segmentation_facets.get_data();
                const auto vertex_count=volume->mesh().its.vertices.size();
                const auto facet_count=volume->mesh().its.indices.size();
                const auto other_before=std::array<TriangleSelector::TriangleSplittingData,3>{
                    volume->seam_facets.get_data(),volume->supported_facets.get_data(),volume->fuzzy_skin_facets.get_data()};
                Transform3d metric=volume->get_matrix();
                if(!object->instances.empty()) {
                    metric=object->instances.front()->get_matrix()*metric;
                    const Eigen::Matrix3d gram=metric.linear().transpose()*metric.linear();
                    for(const auto* instance:object->instances) {
                        const Transform3d candidate=instance->get_matrix()*volume->get_matrix();
                        require((candidate.linear().transpose()*candidate.linear()).isApprox(gram,1e-12),
                            "Prototype rejects shared annotations with differing instance physical metrics");
                    }
                }
                Json item={{"object_index",oi},{"volume_index",vi},{"facets",facet_count},
                    {"vertices",vertex_count},{"original_import",import_report(original,*volume)}};
                auto result=SurfacePaintLegacyApprox::convert(original,volume->mesh().its,metric,options);
                item["conversion_failure"]=SurfacePaintLegacyApprox::failure_name(result.failure);
                item["conversion_detail"]=result.detail;
                item["metrics"]=metrics_json(result.metrics);
                report["volumes"].push_back(item);
                require(bool(result),"Conversion rejected: see per-volume report");
                require(volume->mmu_segmentation_facets.get_data()==original,"Converter changed input annotation");
                const auto accepted=import_report(*result.annotation,*volume,result.annotation->triangles_to_split.empty(),options.max_nodes);
                report["volumes"].back()["converted_import"]=accepted;
                require(accepted["accepted"].get<bool>(),"Converted annotation rejected by production importer");
                TriangleSelector deferred_entry(volume->mesh(), 0.6f,
                    TriangleSelector::SourceGeometryMode::DeferredGpuEntry);
                const bool empty_paint=result.annotation->triangles_to_split.empty();
                const bool deferred_accepted=empty_paint
                    ? deferred_entry.serialize()==*result.annotation && !deferred_entry.has_deferred_state()
                    : deferred_entry.defer_deserialize(*result.annotation);
                report["volumes"].back()["deferred_gui_admission"]=deferred_accepted;
                report["volumes"].back()["deferred_gui_admission_kind"]=empty_paint?"implicit_default":"deferred_annotation";
                require(deferred_accepted,"Converted annotation rejected by production deferred GUI entry");
                require(deferred_entry.serialize()==*result.annotation,
                    "Deferred GUI entry changed converted annotation");
                volume->mmu_segmentation_facets.set_serialized(std::move(*result.annotation));
                require(volume->mesh().its.vertices.size()==vertex_count &&
                    volume->mesh().its.indices.size()==facet_count,"Conversion changed geometry counts");
                require(volume->seam_facets.get_data()==other_before[0] &&
                    volume->supported_facets.get_data()==other_before[1] &&
                    volume->fuzzy_skin_facets.get_data()==other_before[2],"Conversion changed another annotation channel");
                ++painted;
            }
        }
        require(painted>0,"No painted model part found");
        // Complete legacy unresolved mappings only in the diagnostic copy.
        const auto* colors=config.option<ConfigOptionStrings>("filament_colour");
        const auto* nozzles=config.option<ConfigOptionFloats>("nozzle_diameter");
        const auto* saved_map=config.option<ConfigOptionInts>("filament_map");
        require(colors && nozzles && !nozzles->values.empty(),"Staging export requires explicit filament/nozzle inventory");
        const std::vector<int> raw_map=saved_map?saved_map->values:std::vector<int>{};
        if(!validate_complete_filament_map(raw_map,colors->values.size(),nozzles->values.size()).empty()) {
            require(nozzles->values.size()==1 && raw_map.size()<=colors->values.size() &&
                std::all_of(raw_map.begin(),raw_map.end(),[](int nozzle){return nozzle==0 || nozzle==1;}),
                "Diagnostic resolves only missing single-nozzle assignments, never invalid/manual multi-nozzle mappings");
            const auto resolved=normalize_filament_map(raw_map,colors->values.size(),nozzles->values.size());
            config.set_key_value("filament_map",new ConfigOptionInts(resolved));
            config.set_key_value("filament_map_2",new ConfigOptionInts(build_filament_map_2(resolved)));
            config.set_key_value("filament_map_mode",new ConfigOptionEnum<FilamentMapMode>(fmmAutoForSaving));
            report["staging_config_adjustments"]={{"reason","Complete unresolved legacy mapping for production export only"},
                {"original_map",raw_map},{"resolved_map",resolved}};
        }
        StoreParams params;
        const auto output_name=output.u8string();
        params.path=output_name.c_str();params.model=&model;params.config=&config;
        params.plate_data_list=extras.plates;params.project_presets=extras.presets;
        params.strategy=SaveStrategy::Zip64|SaveStrategy::Silence;
        require(store_bbs_3mf(params),"Production export of converted copy failed");
        require(afs::file_size(output)>1024,"Converted project is empty");
        Model reopened; Extras reread; DynamicPrintConfig reread_config;
        ConfigSubstitutionContext resub(ForwardCompatibilitySubstitutionRule::EnableSilent);
        require(load_bbs_3mf(output_name.c_str(),&reread_config,&resub,&reopened,&reread.plates,
            &reread.presets,&native,&version,nullptr,LoadStrategy::LoadModel|LoadStrategy::Silence),"Converted copy reload failed");
        require(reopened.objects.size()==model.objects.size(),"Reload object count changed");
        for(size_t oi=0;oi<model.objects.size();++oi) {
            require(reopened.objects[oi]->volumes.size()==model.objects[oi]->volumes.size(),"Reload volume count changed");
            for(size_t vi=0;vi<model.objects[oi]->volumes.size();++vi) {
                const auto* a=model.objects[oi]->volumes[vi];const auto* b=reopened.objects[oi]->volumes[vi];
                require(a->mesh().its.vertices==b->mesh().its.vertices && a->mesh().its.indices==b->mesh().its.indices,
                    "Converted copy did not preserve exact geometry on reload");
                require(a->seam_facets.get_data()==b->seam_facets.get_data() &&
                    a->supported_facets.get_data()==b->supported_facets.get_data() &&
                    a->fuzzy_skin_facets.get_data()==b->fuzzy_skin_facets.get_data(),
                    "Other annotation channels failed converted-copy roundtrip");
                require(a->mmu_segmentation_facets.get_data()==b->mmu_segmentation_facets.get_data(),
                    "Converted annotation failed file roundtrip");
            }
        }
        report["status"]="passed_component_scope";
        report["converted_reload_verified"]=true;
        exit_code=0;
    } catch(const std::exception& error) { report["error"]=error.what(); }
    std::ofstream stream(report_path,std::ios::binary);
    stream << report.dump(2);
    require(bool(stream),"Cannot write diagnostic report");
    std::cout << "LegacyApproxAsset status=" << report["status"].get<std::string>()
        << " volumes=" << report["volumes"].size() << " report=" << report_path.u8string() << '\n';
    return exit_code;
}
}
#ifdef _WIN32
int wmain(int argc,wchar_t** argv) {
    try { std::vector<std::string> args; for(int i=0;i<argc;++i) args.push_back(boost::nowide::narrow(argv[i])); return run(args); }
    catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
#else
int main(int argc,char** argv) {
    try {return run(std::vector<std::string>(argv,argv+argc));}
    catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
#endif
