// Optional local-asset CPU diagnostic linked against production libslic3r_gui.
// No wxApp/GL, geometry-only substitute or TriangleSelector tree expansion.
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityReloadImport.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/EntryPreparationPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "RegressionMetrics.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include <atomic>
#include <chrono>
#include <thread>
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityEntryImport.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/HierarchyCompatibilityBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactDisplayCompile.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactDisplayPreparationPolicy.hpp"
#include <algorithm>
#include <filesystem>
#include <memory>
#include <iostream>
#include <stdexcept>
using namespace Slic3r;
using namespace Slic3r::GUI;
static void check(bool ok,const char* why){if(!ok)throw std::runtime_error(why);}
struct Extras { PlateDataPtrs plates; std::vector<Preset*> presets;
    ~Extras(){release_PlateData_list(plates);for(auto* p:presets)delete p;} };
// Capacity-only observation of the opt-in product representation. This probe
// never creates an eager selector for the real asset merely to measure savings.
struct ActualLazySourceProbe : TriangleSelector {
    using TriangleSelector::TriangleSelector;
    uint64_t expected_eager_source_bytes() const {
        return uint64_t(m_mesh.its.indices.size())*sizeof(Triangle)+
            uint64_t(m_mesh.its.vertices.size())*sizeof(Vertex);
    }
    uint64_t triangle_capacity_bytes() const { return uint64_t(m_triangles.capacity())*sizeof(Triangle); }
    uint64_t vertex_capacity_bytes() const { return uint64_t(m_vertices.capacity())*sizeof(Vertex); }
    bool no_mutable_source_storage() const {
        return m_triangles.empty()&&m_vertices.empty()&&m_triangles.capacity()==0u&&m_vertices.capacity()==0u;
    }
};
static uint64_t actual_probe_input_copy_charge(const TriangleSelector::TriangleSplittingData& data)
{
    return gpu_paint_entry_add(4096u,gpu_paint_entry_add(
        gpu_paint_entry_mul(data.triangles_to_split.size(),sizeof(TriangleSelector::TriangleBitStreamMapping)),
        gpu_paint_entry_add((uint64_t(data.bitstream.size())+7u)/8u,(uint64_t(data.used_states.size())+7u)/8u)));
}
static uint64_t actual_probe_root_work_bound(const TriangleSelector::TriangleSplittingData& data)
{
    uint64_t largest=0u;
    for(size_t root=0u;root<data.triangles_to_split.size();++root){
        const auto begin=data.triangles_to_split[root].bitstream_start_idx;
        const auto next=root+1u<data.triangles_to_split.size()?data.triangles_to_split[root+1u].bitstream_start_idx:-1;
        const uint64_t end=root+1u<data.triangles_to_split.size()?(next<0?UINT64_MAX:uint64_t(next)):uint64_t(data.bitstream.size());
        const uint64_t bound=begin<0?0u:gpu_paint_entry_root_work_bound(uint64_t(begin),end,data.bitstream.size());
        check(bound!=0u,"original source root has an invalid finite work bound");largest=std::max(largest,bound);
    }
    return largest;
}
int main(int argc,char** argv)
{
    if(argc!=3 && !(argc==4 && std::string(argv[3])=="--publication-consumers")){std::cerr<<"Usage: actual_height_import_probe asset.3mf metrics.json [--publication-consumers]\n";return 2;}
    const bool measure_consumers=argc==4;
    Model model;Extras extras;ModelVolume* volume=nullptr;
    uint64_t original_token=0,original_timestamp=0;
    GpuPaintSparseHierarchyStoreOwner imported;
    std::unique_ptr<ActualLazySourceProbe> lazy;
    GpuPaintTest::RegressionMetrics metrics("actual_large_height_original_paint_import",
        "Current163589588-byte3MF loaded once; opt-in lazy source arrays have measured zero capacity and theoretical eager355.28MiB bound; actual OS/ledger pre/post planning only plus unchanged direct exact99M decoder. Original paint retained; CPU process/ledger sampling includes diagnostic serialization temporaries and immutable neighbors/normals. No GUI, GL, real asynchronous complete entry, GPU headroom measurement, low-RAM-machine claim or geometry-only fallback");
    metrics.run("production_load_preserves_original_paint",[&](auto& sample){
        check(std::filesystem::file_size(argv[1])==163589588u,"wrong asset size: require exact new-save-8 source");
        DynamicPrintConfig config;
        ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
        bool is_bbl=false;Semver version;
        check(load_bbs_3mf(argv[1],&config,&substitutions,&model,&extras.plates,&extras.presets,
            &is_bbl,&version,nullptr,LoadStrategy::LoadModel|LoadStrategy::Silence),"production3MF load failed");
        for(auto* object:model.objects)for(auto* candidate:object->volumes)
            if(candidate->is_model_part()&&candidate->mesh().facets_count()==8461756u){
                check(volume==nullptr,"ambiguous8M model part");volume=candidate;
            }
        check(volume&&volume->mesh().its.vertices.size()==4244886u&&volume->is_mm_painted(),
            "actual geometry or persisted paint was not loaded");
        const auto& annotation=volume->mmu_segmentation_facets;
        check(annotation.get_data().triangles_to_split.size()==2420040u,
            "wrong annotation roots: original painted asset cannot be substituted");
        check(gpu_paint_authority_annotation_token(annotation.get_data(),original_token)&&
            original_token==15439889346104766820ull,"original full annotation token mismatch");
        original_timestamp=annotation.timestamp();
        sample.sample_host("original_geometry_and_paint_loaded",surface_paint_host_memory().stats().used_bytes);
        std::cout<<"ActualHeightImportAsset facets="<<volume->mesh().facets_count()
            <<" vertices="<<volume->mesh().its.vertices.size()<<" roots="<<annotation.get_data().triangles_to_split.size()
            <<" annotation_token="<<original_token<<" imported_3mf_paint=1 geometry_only=0\n";
    });
    metrics.run("actual_original_paint_lazy_source_arrays_zero_capacity",[&](auto& sample){
        check(volume!=nullptr&&original_token!=0u,"production source must load once before lazy selector observation");
        sample.sample_host("before_actual_optin_selector_constructor",surface_paint_host_memory().stats().used_bytes);
        lazy=std::make_unique<ActualLazySourceProbe>(volume->mesh(),0.2f,TriangleSelector::SourceGeometryMode::DeferredGpuEntry);
        check(lazy->source_geometry_deferred()&&!lazy->has_deferred_state()&&lazy->no_mutable_source_storage(),
            "actual opt-in constructor allocated mutable source arrays");
        sample.sample_host("actual_optin_constructor_source_capacity_zero",surface_paint_host_memory().stats().used_bytes);
        check(lazy->defer_deserialize(volume->mmu_segmentation_facets.get_data())&&lazy->source_geometry_deferred()&&
            lazy->has_deferred_state()&&lazy->no_mutable_source_storage()&&
            lazy->serialize()==volume->mmu_segmentation_facets.get_data()&&
            volume->mmu_segmentation_facets.timestamp()==original_timestamp,
            "actual source defer/reset must keep both source capacities zero and exact original paint");
        check(lazy->expected_eager_source_bytes()==372541392ull,
            "actual8M original triangle/vertex eager-capacity bound changed; inspect the measured platform layout");
        uint64_t after_token=0u;
        check(gpu_paint_authority_annotation_token(volume->mmu_segmentation_facets.get_data(),after_token)&&
            after_token==original_token,"lazy construction/defer changed the original full annotation token");
        sample.sample_host("actual_optin_painted_defer_source_capacity_zero",surface_paint_host_memory().stats().used_bytes);
        std::cout<<"ActualLazyEntrySource source_geometry_deferred=1 original_annotation_preserved=1"
            <<" triangle_capacity_bytes="<<lazy->triangle_capacity_bytes()<<" vertex_capacity_bytes="<<lazy->vertex_capacity_bytes()
            <<" source_mutable_capacity_bytes=0 avoided_eager_source_capacity_bytes="<<lazy->expected_eager_source_bytes()
            <<" expected_bound_not_process_delta=1 eager_large_selector_created=0 source_3mf_load_count=1"
            <<" actual_gui_entry=0 actual_gl=0 actual_async_entry=0 fake_os=0\n";
    });
    metrics.run("exact_original_annotation_import",[&](auto& sample){
        check(volume!=nullptr&&original_token!=0u,"production source load must succeed before import");
        GpuPaintAuthorityReloadImportRequest request;
        request.volume_id=volume->id().id;request.facet_count=8461756u;
        request.new_epoch_revision={1u,1u,1u,0u};
        request.structural_node_budget=gpu_paint_sparse_hierarchy_node_budget();
        // The actual GUI admitted exactly this private quota on the successful
        // second entry. This diagnostic does not raise it to the4GiB task cap.
        request.max_output_bytes=2959468048ull;
        const auto& source_data=volume->mmu_segmentation_facets.get_data();
        const auto before_host=surface_paint_query_host_memory();const auto before_ledger=surface_paint_host_memory().stats();
        const auto preparation=gpu_paint_plan_entry_preparation(before_host,before_ledger,actual_probe_input_copy_charge(source_data),
            request.facet_count,source_data.triangles_to_split.size(),source_data.bitstream.size()/4u,
            sizeof(SurfacePaintHierarchyNodeSnapshot),actual_probe_root_work_bound(source_data),request.max_output_bytes);
        std::cout<<"ActualLazyEntryPreparationPlan host_total_bytes="<<before_host.total_bytes
            <<" host_available_bytes="<<before_host.available_bytes<<" host_available_valid="<<before_host.available_valid
            <<" paint_owned_bytes="<<before_ledger.used_bytes<<" paint_limit_bytes="<<before_ledger.limit_bytes
            <<" host_headroom="<<preparation.host_headroom<<" anticipated_worker_input_copy_bytes="<<preparation.input_bytes
            <<" planned_private_limit="<<preparation.private_limit<<" direct_decoder_limit="<<request.max_output_bytes
            <<" downstream_host_reserve="<<preparation.downstream_host_reserve<<" host_admitted="<<preparation.host_admitted
            <<" downstream_gpu_reserve="<<preparation.downstream_gpu_reserve
            <<" planning_probe_only=1 actual_async_entry=0 gpu_admission_measured=0 fake_os=0\n";
        sample.sample_host("actual_os_entry_preparation_plan_before_unchanged_direct_decoder",before_ledger.used_bytes);
        GpuPaintAuthorityReloadImportReport report;
        const auto status=gpu_paint_import_authority_store_from_annotation(
            volume->mmu_segmentation_facets.get_data(),request,imported,report);
        const auto after_host=surface_paint_query_host_memory();const auto after_ledger=surface_paint_host_memory().stats();
        const auto publication=gpu_paint_plan_entry_publication(after_host,after_ledger,request.facet_count,
            report.retained_counts());
        std::cout<<"ActualLazyEntryPublicationPlan host_total_bytes="<<after_host.total_bytes
            <<" host_available_bytes="<<after_host.available_bytes<<" host_available_valid="<<after_host.available_valid
            <<" paint_owned_bytes="<<after_ledger.used_bytes<<" paint_limit_bytes="<<after_ledger.limit_bytes
            <<" host_headroom="<<publication.host_headroom<<" downstream_host_reserve="<<publication.downstream_host_reserve
            <<" host_admitted="<<publication.host_admitted<<" downstream_gpu_reserve="<<publication.downstream_gpu_reserve
            <<" exact_canonical_nodes="<<report.explicit_node_count<<" exact_retained_roots="<<report.explicit_root_count
            <<" private_peak_bytes="<<report.private_peak_bytes<<" private_live_bytes="<<report.private_live_bytes
            <<" planning_probe_only=1 original_direct_decoder_preserved=1 actual_async_entry=0 gpu_admission_measured=0 fake_os=0\n";
        check(lazy&&lazy->source_geometry_deferred()&&lazy->has_deferred_state()&&lazy->no_mutable_source_storage(),
            "direct exact import must not allocate source geometry in the independent opt-in selector");
        uint64_t after_token=0;
        check(gpu_paint_authority_annotation_token(volume->mmu_segmentation_facets.get_data(),after_token)&&
            after_token==original_token&&volume->mmu_segmentation_facets.timestamp()==original_timestamp,
            "even rejected import must preserve the full original annotation and timestamp");
        sample.sample_host("exact_import_finished_original_annotation_unchanged",surface_paint_host_memory().stats().used_bytes);
        std::cout<<"ActualHeightImportResult status="<<gpu_paint_authority_reload_import_status_name(status)
            <<" failure="<<gpu_paint_entry_failure_name(report.failure)
            <<" source_nodes="<<report.legacy_source_node_count<<" canonical_nodes="<<report.explicit_node_count
            <<" roots="<<report.explicit_root_count<<" private_peak="<<report.private_peak_bytes
            <<" private_live="<<report.private_live_bytes<<" private_limit="<<request.max_output_bytes
            <<" node_limit="<<request.structural_node_budget<<" peak_root_nodes="<<report.peak_root_nodes
            <<" root_work_limit="<<report.root_work_limit<<" semantic_equivalence="<<report.semantic_equivalence_verified
            <<" original_annotation_preserved=1 history_created=0 full_topology_built=0 geometry_only=0\n";
        check(status==GpuPaintAuthorityReloadImportStatus::Imported&&imported.initialized&&
            report.semantic_equivalence_verified&&report.exact_legacy_value_validated&&
            report.legacy_source_node_count==99472248u&&report.explicit_node_count==99472248u&&
            report.explicit_root_count==2420040u&&report.annotation_token==original_token,
            "current original paint must enter exact complete canonical Store under the observed production quota");
    });
    if(measure_consumers) metrics.run("actual_publication_consumers_measured_overlap",[&](auto& sample){
        check(imported.initialized,"exact Store required before consumer measurements");
        const auto receipt=imported.store.snapshot_receipt();
        const auto before=surface_paint_host_memory().stats();
        const auto machine=surface_paint_query_host_memory();
        const auto plan=gpu_paint_plan_entry_publication(machine,before,8461756u,{2420040u,99472248u,24263052u});
        check(plan.host_admitted,"real OS/ledger must admit the consumer probe; no budget override");
        std::shared_ptr<const GpuPaintWorkingPageArchive> archive;
        SurfacePaintHostVector<uint32_t> words;
        GpuPaintCompactDisplayCompile::Roots compact_roots;
        // Keep actual archive metadata and compact groups alive together. This
        // scope enforces the existing production publication reserve as well
        // as the unchanged global ledger, rather than merely printing a plan.
        SurfacePaintHostMemoryScope consumer_window(plan.downstream_host_reserve);
        archive=CanonicalPageSource::create(receipt,8461756u);
        check(archive&&archive->canonical_source&&archive->canonical_source->has_compatibility_receipt(),
            "actual canonical Page source creation failed");
        check(archive->canonical_source->receipt().hierarchy_shared()==receipt.hierarchy_shared()&&
            &archive->canonical_source->receipt().snapshot().nodes==&receipt.snapshot().nodes,
            "canonical source must share the actual immutable 99M hierarchy");
        const auto source_live=consumer_window.used_bytes, source_peak=consumer_window.peak_bytes;
        sample.sample_host("actual_page_source_ready_with_shared_canonical_store",surface_paint_host_memory().stats().used_bytes);
        uint64_t groups=0u,mixed_roots=0u;
        for(const auto visits:archive->block_page_visits)groups+=visits;
        for(size_t i=0u;i<archive->roots.size();++i)if((archive->roots[i].node[1]&7u)==3u)++mixed_roots;
        const size_t word_limit=size_t(groups*4u);
        check(word_limit==99472248u-2420040u,"real archive physical groups differ from canonical count");
        uint32_t max_material=0u;uint64_t visited=0u,physical_words=0u;
        {
            GpuPaintArchiveReadCursor cursor(*archive,GpuPaintArchiveReadCursor::compact_cached_blocks);
            const auto compact_plan=gpu_paint_compact_display_allocation_plan(groups,mixed_roots,
                size_t(1u<<27u),cursor.cache_limit_bytes(),plan.downstream_host_reserve-source_live,UINT64_MAX);
            check(compact_plan.admitted(),"remaining existing publication window must admit actual compact plan");
            words.reserve(compact_plan.word_count);compact_roots.reserve(size_t(mixed_roots));
            std::atomic<bool> cancelled{false};const char* failure=nullptr;
            const GpuPaintCompactDisplayCompile::Roots reused;
            check(GpuPaintCompactDisplayCompile::compile(*archive,cursor,nullptr,reused,0u,
                groups,size_t(mixed_roots),word_limit,words,compact_roots,max_material,nullptr,
                cancelled,visited,physical_words,failure)==GpuPaintCompactDisplayCompile::Result::Complete,
                "production full compact CPU consumer failed");
        }
        check(words.size()==word_limit&&compact_roots.size()==mixed_roots&&max_material<=4u&&
            consumer_window.valid&&consumer_window.rejected_bytes==0u,
            "actual compact group/root/material/bounded accounting mismatch");
        const auto overlap_live=consumer_window.used_bytes, overlap_peak=consumer_window.peak_bytes;
        sample.sample_host("actual_source_and_compact_groups_overlap",surface_paint_host_memory().stats().used_bytes);
        consumer_window.close();
        std::cout<<"ActualPublicationConsumers source_live_bytes="<<source_live<<" source_peak_bytes="<<source_peak
            <<" compact_group_capacity_bytes="<<words.capacity()*sizeof(uint32_t)
            <<" compact_root_capacity_bytes="<<compact_roots.capacity()*sizeof(GpuPaintCompactDisplayCompile::Roots::value_type)
            <<" source_compact_overlap_live_bytes="<<overlap_live<<" source_compact_overlap_peak_bytes="<<overlap_peak
            <<" publication_reserve_bytes="<<plan.downstream_host_reserve
            <<" remaining_reserve_at_measured_peak="<<(plan.downstream_host_reserve-overlap_peak)
            <<" mixed_roots="<<mixed_roots<<" compact_groups="<<words.size()/4u
            <<" canonical_receipt_shared=1 full_99M_snapshot_copied=0 real_allocator_scope=1"
            <<" actual_source_create=1 actual_compact_group_consumer=1 actual_compact_cpu_compile=1 actual_full_projection=0"
            <<" actual_gui_entry=0 actual_gl=0 fake_os=0\n";
        archive.reset();SurfacePaintHostVector<uint32_t>().swap(words);
        GpuPaintCompactDisplayCompile::Roots().swap(compact_roots);
        check(surface_paint_host_memory().stats().used_bytes==before.used_bytes,
            "consumer owners must release to original Store-only ledger");
        sample.sample_host("actual_consumer_owners_released_store_retained",surface_paint_host_memory().stats().used_bytes);
        uint64_t token=0u;
        check(gpu_paint_authority_annotation_token(volume->mmu_segmentation_facets.get_data(),token)&&
            token==original_token&&volume->mmu_segmentation_facets.timestamp()==original_timestamp,
            "consumer diagnostics changed original annotation");
    });
    if(measure_consumers) metrics.run("actual_async_cpu_publication_admission_sample",[&](auto& sample){
        // Retire the direct diagnostic import first: a second full Store is not
        // part of the real entry overlap and must not distort this measurement.
        imported=GpuPaintSparseHierarchyStoreOwner{};
        GpuPaintAuthorityModelVolumeKey key;
        key.project_identity=model.id().id;key.volume_id=volume->id().id;
        for(const auto* object:model.objects)for(const auto* part:object->volumes)
            if(part==volume)key.object_id=object->id().id;
        check(gpu_paint_hierarchy_compatibility_mesh_hash(volume->mesh(),key.mesh_hash),"actual async mesh hash");
        GpuPaintAuthorityReloadImportRequest request;
        request.volume_id=key.volume_id;request.facet_count=8461756u;
        request.new_epoch_revision={1u,1u,1u,0u};
        request.structural_node_budget=gpu_paint_sparse_hierarchy_node_budget();
        request.max_output_bytes=2959468048ull;
        GpuPaintAuthorityEntryImport task(key,request,original_timestamp,original_token);
        sample.sample_host("actual_async_before_frozen_input_and_worker",surface_paint_host_memory().stats().used_bytes);
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(180);
        bool done=task.advance(volume->mmu_segmentation_facets.get_data());
        while(!done&&std::chrono::steady_clock::now()<deadline){
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            done=task.advance(volume->mmu_segmentation_facets.get_data());
        }
        check(done,"real async CPU publication deadline");
        GpuPaintAuthorityReloadImportReport report;task.take(imported,report);
        check(report.status==GpuPaintAuthorityReloadImportStatus::Imported&&imported.initialized&&
            report.explicit_node_count==99472248u&&report.explicit_root_count==2420040u&&
            report.annotation_token==original_token,"actual async decoder/publication must admit under actual OS/ledger");
        sample.sample_host("actual_async_published_candidate_after_input_release",surface_paint_host_memory().stats().used_bytes);
        std::cout<<"ActualAsyncPublication status="<<gpu_paint_authority_reload_import_status_name(report.status)
            <<" host_reserve="<<report.downstream_host_reserve
            <<" canonical_nodes="<<report.explicit_node_count<<" annotation_token="<<report.annotation_token
            <<" actual_async_entry=1 actual_gui_entry=0 actual_gl=0 gpu_admission_measured=0 fake_os=0 budget_override=0\n";
    });
    try{metrics.write(argv[2]);}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    return metrics.passed()?0:1;
}
