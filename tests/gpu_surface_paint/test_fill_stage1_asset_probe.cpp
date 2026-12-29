#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageRegionSession.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuSparsePageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageFillBatch.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalStoreValue.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityReloadImport.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageFillMembers.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include <iostream>
#include <fstream>
#include <thread>
#include <boost/nowide/args.hpp>
using namespace Slic3r;using namespace Slic3r::GUI;
namespace fill=PageFill::cpu_sparse;using Ses=fill::RegionSession;
void demand(bool b,const char*s){if(!b)throw std::runtime_error(s);}
struct Input{TriangleMesh mesh;SurfacePaintFacetTopology topo;GpuPaintCanonicalStoreOwner owner;
 static void check(const void*p){if(!static_cast<const Input*>(p)->owner.current())throw std::runtime_error("source lost");}};
static fill::PageSource::Costs source_costs;
static std::unique_ptr<fill::Source> make(const void*p,Ses::Progress progress,void*ctx){
 auto&a=*static_cast<Input*>(const_cast<void*>(p));source_costs={};source_costs.timing=false;
 return std::make_unique<fill::PageSource>(a.owner,a.topo,progress,ctx,&source_costs,32u,256u,true,1u,false,fill::QueryDeadline::Clock::time_point::max(),Ses::host_limit_bytes);
}
static Ses::SourceStats stats(const fill::Source&s){auto&p=static_cast<const fill::PageSource&>(s);return {p.page_reads(),p.group_count(),p.source_content_peak_bytes(),p.configured_source_content_bytes()};}
static double ms(Ses::Clock::time_point t){return std::chrono::duration<double,std::milli>(Ses::Clock::now()-t).count();}
struct Extras {
 PlateDataPtrs plates;std::vector<Preset*> presets;
 ~Extras(){release_PlateData_list(plates);for(auto* p:presets)delete p;}
};
static uint64_t hash_cells(const GpuPaintRegionEdit& region){
 uint64_t hash=1469598103934665603ull;
 for(size_t i=0;i<region.cell_count();++i)for(const auto cell:{region.cell_at(i)})for(uint64_t word:{uint64_t(cell.key.facet_id),uint64_t(cell.key.level),cell.key.child_path})
  for(unsigned byte=0;byte<8;++byte){hash^=uint8_t(word>>(byte*8));hash*=1099511628211ull;}
 return hash;
}
template<class Rows> static uint64_t hash_rows(const Rows& rows){
 uint64_t h=1469598103934665603ull;
 for(const auto& row:rows)for(uint32_t word:row)for(unsigned byte=0;byte<4;++byte){h^=uint8_t(word>>(byte*8));h*=1099511628211ull;}
 return h;
}
#include "FillStage1PageGrowth.hpp"
#include "ContourUnionOracle.hpp"
// Replays the original cone through ZIP3MF load, authority import, Page query,
// member sharing and bounded RegionCells consumption. It never edits/saves the input.
// This CPU integration probe does not certify GUI latency or GPU publication.
int main(int argc,char**argv)try{
 boost::nowide::args unicode_args(argc,argv);
 stage1_page_growth();
 demand(argc>=3,"usage: probe RESOURCES CONE.3mf [--multi-path] [--handoff-only] [--angle30] [--two-pass]");
 bool multi=false,handoff_only=false,angle30=false,two_pass=false;
 for(int i=3;i<argc;++i){const std::string flag=argv[i];
  if(flag=="--multi-path")multi=true;else if(flag=="--handoff-only")handoff_only=true;
  else if(flag=="--angle30")angle30=true;else if(flag=="--two-pass")two_pass=true;
  else demand(false,"unknown asset probe option");}
 demand(!handoff_only||multi,"handoff-only requires multi-path asset");
 std::cout<<"query_angle="<<(angle30?30:-1)<<" boundary_reference_two_pass="<<two_pass<<std::endl;
 if(handoff_only)std::cout<<"scope=hover_handoff_only cold_click_not_tested=1"<<std::endl;
 const uint64_t expected_members=multi?2477540u:1697731u;
 const uint64_t expected_raw_edges=multi?1400270u:1019101u;
 set_resources_dir(argv[1]);
 Model model;Extras extras;DynamicPrintConfig config;
 ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);bool bbl=false;Semver version;
 demand(load_bbs_3mf(argv[2],&config,&substitutions,&model,&extras.plates,&extras.presets,&bbl,&version,nullptr,
  LoadStrategy::LoadModel|LoadStrategy::Silence),"production ZIP3MF load");
 ModelVolume* vol=nullptr;
 for(auto* object:model.objects)for(auto* v:object->volumes)if(v->is_model_part()&&v->mesh().facets_count()==722u){demand(!vol,"ambiguous cone");vol=v;}
 demand(vol&&vol->is_mm_painted(),"expected painted 722-face cone");
 auto a=std::make_shared<Input>();a->mesh=vol->mesh();const uint32_t nf=722u;
 const uint32_t face=multi?537u:567u;
 const std::array<float,3> bary=multi?std::array<float,3>{.1273007208376734f,.19728443078791139f,.6754148483744152f}:
  std::array<float,3>{.23520627617835999f,.43288376927375793f,.3319099545478821f};
 PaintTopologyBuildReport tr;demand(surface_paint_build_facet_topology(a->mesh.its,a->topo,tr)==PaintTopologyBuildResult::Success,"topology");
 uint64_t annotation=0;demand(gpu_paint_authority_annotation_token(vol->mmu_segmentation_facets.get_data(),annotation),"annotation identity");
 GpuPaintAuthorityReloadImportRequest req;req.volume_id=287u;req.facet_count=nf;req.new_epoch_revision={1,1,10,0};req.structural_node_budget=multi?14000000u:6000000u;req.max_output_bytes=multi?442096576ull:(256ull<<20);
 GpuPaintSparseHierarchyStoreOwner imported;GpuPaintAuthorityReloadImportReport report;const auto entered=Ses::Clock::now();
 auto imported_status=gpu_paint_import_authority_store_from_annotation(vol->mmu_segmentation_facets.get_data(),req,imported,report);
 std::cout<<"import status="<<gpu_paint_authority_reload_import_status_name(imported_status)<<" nodes="<<report.explicit_node_count<<" visible_hash="<<report.visible_hash<<" structure_hash="<<report.structure_hash<<" ms="<<ms(entered)<<std::endl;
 demand(imported_status==GpuPaintAuthorityReloadImportStatus::Imported&&report.explicit_node_count==(multi?12646502u:5266610u)&&
 report.visible_hash==(multi?7799999580411266386ull:17827852358288827246ull),"cone import identity");
 auto receipt=imported.store.snapshot_receipt();auto archive=CanonicalPageSource::create(receipt,nf);
 auto projection=std::make_shared<GpuPaintCanonicalPageReceipt>();
 demand(GpuPaintCanonicalPageReceipt::prepare_store_projection(archive,receipt,req.new_epoch_revision,receipt.identity(),nf,SurfacePaintState::Unpainted,*projection),"projection");
 GpuPaintCanonicalStoreShadowReport sh;demand(a->owner.seed_store_projection(projection,req.new_epoch_revision,receipt.identity(),receipt.hierarchy_shared(),8u,sh)==GpuPaintCanonicalStoreShadowStatus::Seeded,"seed");
 std::cout<<"mode=stage1"<<" face="<<face<<" bary="<<bary[0]<<","<<bary[1]<<","<<bary[2]<<" nodes="<<archive->page_semantic_tree->identity.logical_node_count<<" visible_hash="<<archive->page_semantic_tree->identity.visible_hash<<std::endl;
 const auto baseline=a->owner.current_page_baseline();
 uint64_t expected_hash=0;const auto click_begin=Ses::Clock::now();
 if(!handoff_only) {
  SurfacePaintHostMemoryScope scope(128ull<<20);
  surface_paint_host_memory().acquire(Ses::control_reserve_bytes,SurfacePaintHostMemoryKind::Scratch);
  {
   fill::PageSource page(a->owner,a->topo,nullptr,nullptr,nullptr,32u,256u,true,1u,false);
   const auto node=archive->root(face)->node;
   demand((node[1]&7u)==3u,"mixed root required");
   auto other=node;++other[3];const auto first=page.node_token(node),changed=page.node_token(other);
   demand(first!=changed&&page.node_token(node)==first,"Page generation lookup aliased");
   bool refused=false;try{page.children(changed&0x7fffffffu);}catch(const std::runtime_error&){refused=true;}
   demand(refused,"wrong Page generation accepted");page.reset_tokens();
   const auto picked=fill::page_hit(page,face,bary);
   const auto ids=a->mesh.its.indices[face];
   const auto point=bary[0]*a->mesh.its.vertices[ids[0]]+bary[1]*a->mesh.its.vertices[ids[1]]+bary[2]*a->mesh.its.vertices[ids[2]];
   std::cout<<"seed material="<<picked.material<<" key="<<picked.key[0]<<","<<picked.key[1]<<","<<picked.key[2]<<","<<picked.key[3]
    <<" local_point="<<point.transpose()<<std::endl;
   fill::FillBatchStats stats;
   std::shared_ptr<GpuPaintRegionEdit> region;
   try {region=fill::build_fill_batch(page,1u,[&](size_t){return fill::FillBatchSeed{face,bary};},2u,baseline.revision,nullptr,stats,[]{});}
   catch(const std::exception& error){std::cout<<"cold failure phase="<<stats.phase<<" selected="<<stats.selected
    <<" peak="<<scope.peak_bytes<<" reads="<<page.page_reads()<<" groups="<<page.group_count()<<" reason="<<error.what()<<std::endl;throw;}
   demand(page.children_memo_bytes()==0u&&page.group_count()==0u,"finished click retained query-only memo or handles");
   std::cout<<"cold members="<<region->cell_count()<<std::endl;
   demand(region->cell_count()==expected_members,"cone exact member count");expected_hash=hash_cells(*region);
   size_t consumed=0,spans=0,peak_span=0;
   demand(region->cells.empty()&&region->member_source,"real cone materialized full RegionCells");
   demand(gpu_paint_visit_region_segments(*region,nf,[&](GpuPaintPersistentHierarchyWorkingSegment&& segment){
    demand(segment.roots.size()<=4096u,"real cone batch size");
    consumed+=segment.roots.size();++spans;peak_span=std::max(peak_span,segment.roots.size()*sizeof(segment.roots[0]));return true;
   })&&consumed==expected_members,"real cone batched consumption");
   std::cout<<"batches="<<spans<<" staging_peak="<<peak_span<<" retained="<<region->member_source->retained_bytes()<<std::endl;
   // Frozen from the pre-stage1 exact query at 512 MiB; the old 128 MiB click failed.
   if(!multi)demand(expected_hash==17331687404628494021ull,"pre-stage1 cone exact key oracle differs");
  }
  surface_paint_host_memory().release(Ses::control_reserve_bytes,SurfacePaintHostMemoryKind::Scratch);
  demand(scope.valid&&scope.used_bytes==0u&&scope.peak_bytes<=128ull<<20,"click quota cleanup");
  std::cout<<"click passed cells="<<expected_members<<" hash="<<expected_hash<<" ms="<<ms(click_begin)<<" peak="<<scope.peak_bytes<<std::endl;
 }
 Ses::Input input{{std::shared_ptr<const TriangleMesh>(a,&a->mesh),a,Input::check},make,stats,nullptr};
 if(two_pass)input.boundary_candidate_budget=0u;
 auto session=Ses::create(input);
 Ses::Request request;request.root={face,0u,0u,0u};request.bary=bary;request.angle=angle30?30.f:-1.f;
 std::shared_ptr<const fill::FillMembers> packet;uint32_t selected_material=0u;
 uint64_t builds=0,union_hash=0;
 for(unsigned pass=0;pass<3u;++pass){
  request.compact_render_contours=pass==2u;
  const auto began=Ses::Clock::now();auto id=session->submit(request);std::optional<Ses::Lease> lease;
  while(!(lease=session->poll(id))){demand(ms(began)<35000.,"hover timeout");std::this_thread::sleep_for(std::chrono::milliseconds(5));}
  const auto& result=lease->result();demand(result.complete,result.error.data());
  demand(result.selected.members.size()==expected_members&&result.raw_contour_count==expected_raw_edges,"hover exact output counts");
  if(!multi)demand(hash_rows(result.selected.boundaries)==11546384825700616098ull,"pre-stage1 exact selector boundary changed");
  if(!multi&&pass<2u)demand(historical_red_contour_hash(result.selected.contours)==2512592621279436944ull,"pre-stage1 raw contour oracle differs");
  const auto normalized=contour_union_hash(result.selected.contours);
   std::cout<<"selection_oracle pass="<<pass<<" member_hash="<<hash_rows(result.selected.members)
    <<" boundary_hash="<<hash_rows(result.selected.boundaries)<<" contour_hash="<<hash_rows(result.selected.contours)
    <<" union_hash="<<normalized<<std::endl;
  if(pass==0u)union_hash=normalized;else demand(normalized==union_hash,"compacted contour changed independent exact interval union");
  if(pass==2u)std::cout<<"compact raw="<<result.raw_contour_count<<" merged="<<result.selected.contours.size()<<" union_hash="<<normalized<<" compact_ms="<<result.contour_compaction_ms<<std::endl;
  const auto metrics=session->metrics();
  if(pass==0u)builds=metrics.cache_builds;else demand(metrics.cache_builds==builds,"same-seed oversize graph retried");
  selected_material=result.material;packet=fill::FillMembers::share(result.selected,[]{});
  demand(&packet->selection.members[0]==&result.selected.members[0],"handoff copied exact members");
  std::cout<<"hover pass="<<pass<<" ms="<<ms(began)<<" selection_ms="<<result.selection_ms<<" peak="<<result.host_peak<<" builds="<<metrics.cache_builds
   <<" graph_ms="<<result.graph_build_ms<<" fallback_ms="<<result.fallback_ms
   <<" candidates_used="<<result.selected.boundary_candidates_used<<" candidates="<<result.selected.boundary_candidates
   <<" candidate_peak="<<result.selected.boundary_candidate_peak_bytes<<" candidate_retry="<<result.selected.boundary_candidate_retry
   <<" requery_members="<<result.selected.boundary_requery_members
   <<" workspace_reused="<<result.fallback_workspace_reused<<" summaries_reused="<<result.reused_summaries
   <<" memo_hits="<<metrics.capacity_memo_hits<<" memo_bytes="<<metrics.capacity_memo_bytes<<std::endl;
  const auto lookup_began=Ses::Clock::now();
  for(size_t sample=0;sample<128u;++sample){
   const auto& k=result.selected.members[sample*(result.selected.members.size()-1u)/127u];
   const auto tri=fill::frozen_member_triangle(result.selected,k);
   const double u=double(tri[0][0]+tri[1][0]+tri[2][0])/(3.*double(fill::detail::D));
   const double v=double(tri[0][1]+tri[1][1]+tri[2][1])/(3.*double(fill::detail::D));
   demand(fill::frozen_selection_member(result.selected,k[0],{float(1.-u-v),float(u),float(v)})==k,
    "real asset completed member lookup differs from independently chosen member");
  }
  std::cout<<"completed_lookup count=128 total_ms="<<ms(lookup_began)<<" component_reusable="<<result.component_reusable<<std::endl;
  if(multi){
   // Move to a different proven member. Capacity reuse must survive cursor movement,
   // while the exact selection/contour oracle remains identical.
   size_t first_root_end=1u;
   while(first_root_end<result.selected.members.size()&&
       result.selected.members[first_root_end][0]==result.selected.members[0][0])++first_root_end;
   const auto& key=result.selected.members[first_root_end-1u]; // first proven memo interval, including partial memos
   const auto triangle=fill::frozen_member_triangle(result.selected,key);
   const double u=double(triangle[0][0]+triangle[1][0]+triangle[2][0])/(3.*double(fill::detail::D));
   const double v=double(triangle[0][1]+triangle[1][1]+triangle[2][1])/(3.*double(fill::detail::D));
   request.bary={float(1.-u-v),float(u),float(v)};
   request.root={key[0],0u,0u,0u};
   if(pass>0u)demand(metrics.capacity_memo_hits>=pass,"different proven leaf retried over-capacity graph");
  }
 }
 session->shutdown();demand(session->metrics().session_valid&&session->metrics().session_live_bytes==0u,"hover admission retirement");session.reset();
 // Handoff representation validation against its input selection. This test-only
 // oracle is built outside the production preparation scope and is not counted
 // as production scratch. Paired --two-pass runs supply independent selection evidence.
 std::vector<fill::Key> independent_members;
 if(handoff_only){independent_members.assign(packet->selection.members.begin(),packet->selection.members.end());
  std::sort(independent_members.begin(),independent_members.end());}
 const auto handoff_begin=Ses::Clock::now();
 {
  SurfacePaintHostMemoryScope scope(128ull<<20);
  {
   fill::FillMembers::Admission admitted(scope,*packet);
   auto region=fill::make_fill_region(packet->selection,selected_material,2u,nf,baseline.revision,scope.used_bytes,[]{});
   std::cout<<"handoff preparation_ms="<<ms(handoff_begin)<<" cells="<<region->cell_count()<<std::endl;
   if(!handoff_only)demand(hash_cells(*region)==expected_hash,"handoff and recomputed exact members differ");
   else {
    demand(region->cell_count()==independent_members.size(),"handoff member count");
    size_t consumed=0;
    demand(gpu_paint_visit_region_segments(*region,nf,[&](GpuPaintPersistentHierarchyWorkingSegment&& segment){
     demand(segment.roots.size()<=4096u,"handoff span bound");consumed+=segment.roots.size();return true;
    })&&consumed==independent_members.size(),"handoff exact unique interval validation");
    for(size_t i=0;i<region->cell_count();++i){const auto cell=region->cell_at(i);
     demand(cell.target==2u&&std::binary_search(independent_members.begin(),independent_members.end(),
      fill::Key{cell.key.facet_id,uint32_t(cell.key.child_path),uint32_t(cell.key.child_path>>32u),cell.key.level}),
      "handoff lost or changed an exact member");}
    std::cout<<"handoff_input_all_members_equal=1 hash="<<hash_cells(*region)<<std::endl;
   }
  }
  demand(scope.valid&&scope.used_bytes==0u,"handoff scope cleanup");
  std::cout<<"handoff passed with_validation_ms="<<ms(handoff_begin)<<" peak="<<scope.peak_bytes<<std::endl;
 }
 {
  SurfacePaintHostMemoryScope tiny(1u);bool refused=false;
  try{fill::FillMembers::Admission denied(tiny,*packet);}catch(const SurfacePaintHostMemoryScopeExceeded&){refused=true;}
  demand(refused&&tiny.valid&&tiny.used_bytes==0u,"retained members bypassed cap");packet.reset();
  demand(tiny.valid&&tiny.used_bytes==0u,"foreign member destruction corrupted scope");
 }
 uint64_t after=0;demand(gpu_paint_authority_annotation_token(vol->mmu_segmentation_facets.get_data(),after)&&after==annotation&&
  a->owner.current_page_baseline().revision==baseline.revision,"read-only probe mutated painting");
 std::cout<<(handoff_only?"cone hover/handoff passed; cold click excluded; GPU/GUI/full acceptance not measured":"stage1 cone production preparation passed; GPU/GUI/full acceptance not measured")<<std::endl;
 return 0;
}catch(const std::exception&e){std::cerr<<e.what()<<std::endl;return 1;}
