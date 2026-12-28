#pragma once
// Included by the explicit-asset probe; uses real Page append/publication APIs.
static void stage1_page_growth() {
 Input input;input.mesh=make_cube(2.,2.,2.);const uint32_t facets=uint32_t(input.mesh.facets_count());
 PaintTopologyBuildReport topology;demand(surface_paint_build_facet_topology(input.mesh.its,input.topo,topology)==PaintTopologyBuildResult::Success,"growth topology");
 auto origin=CanonicalPageSource::create_default(facets,SurfacePaintState::Unpainted);
 GpuPaintCanonicalStoreShadowReport report;
 demand(input.owner.seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(origin,{1u,1u,10u,0u}),8u,report)==
  GpuPaintCanonicalStoreShadowStatus::Seeded,"growth baseline");
 std::shared_ptr<const fill::FillMembers> previous_packet;
 uint64_t previous_nodes=0u;
 for(uint32_t depth=1u;depth<=5u;++depth) {
  const auto before=input.owner.current_page_baseline();
  auto stale=std::make_unique<fill::PageSource>(input.owner,input.topo,nullptr,nullptr,nullptr,32u,256u,true,1u,false);
  (void)stale->root_token(0u);
  const auto old_bytes=surface_paint_host_memory().stats().used_bytes;
  stale->release_query_storage();stale->check();
  demand(stale->children_memo_bytes()==0u&&old_bytes-surface_paint_host_memory().stats().used_bytes>=fill::PageSource::memo_storage_bytes,
   "finished source retained query-only allocations");
  const auto source=before.archive->source_page_capacity;
  const auto base=source+before.archive->page_capacity();
  const uint32_t count=((1u<<(2u*depth))-1u)/3u;
  SurfacePaintHostVector<GpuPaintArchivePage,SurfacePaintHostMemoryKind::Archive> pages(count);
  for(uint32_t i=0;i<count;++i) {
   auto& page=pages[i];
   for(uint32_t child=0;child<4u;++child) {
    const uint32_t descendant=4u*i+1u+child;
    const GpuPaintArchiveNode node=descendant<count?GpuPaintArchiveNode{255u,3u,base+descendant,depth+1u}:
     GpuPaintArchiveNode{child==0u?4u:3u,1u,UINT32_MAX,0u};
    std::copy(node.begin(),node.end(),page.begin()+child*4u);
   }
   page[16]=UINT32_MAX;page[17]=depth+1u;page[18]=3u;
  }
  auto archive=GpuPaintWorkingPageArchive::prepare(before.archive,facets,source,
   {{base,{0u},{{255u,3u,base,depth+1u}},std::move(pages)}});
  auto receipt=std::make_shared<GpuPaintCanonicalPageReceipt>();
  const SurfacePaintRevision revision{1u,1u,before.revision.commit_revision+1u,depth};
  demand(archive&&GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(archive,revision,facets,
   before.default_state,before.revision.commit_revision,1u,before.semantic_identity,GpuPaintCanonicalPageAuthorityOperation::Brush,*receipt)==
   GpuPaintTerminalPageCandidateStatus::Prepared,"growing Page candidate");
  auto retention=input.owner.preflight_page_publication(receipt,revision,receipt->page_semantic_identity());
  GpuPaintCanonicalStorePublicationToken transaction;
  demand(input.owner.publish_terminal_page_transaction(receipt,revision,receipt->page_semantic_identity(),8u,retention,transaction,report)==
   GpuPaintCanonicalStoreShadowStatus::Published&&input.owner.commit_page_publication(transaction),"growing Page publication");
  bool rejected=false;try{stale->check();}catch(const std::runtime_error&){rejected=true;}
  demand(rejected,"finished source lost revision protection after real paint publication");stale.reset();
  demand(receipt->page_semantic_identity().logical_node_count>previous_nodes,"paint hierarchy did not grow");
  previous_nodes=receipt->page_semantic_identity().logical_node_count;
  const auto query_begin=Ses::Clock::now();
  SurfacePaintHostMemoryScope scope(128ull<<20);
  {
   fill::PageSource page(input.owner,input.topo,nullptr,nullptr,nullptr,32u,256u,true,1u,false);
   const std::array<float,3> bary{.1f,.7f,.2f};const auto physical=fill::page_hit(page,0u,bary);
   const auto seed=fill::fill_batch_detail::canonical_seed(page,physical);
   const auto selected=fill::select(page,seed,physical.material,nullptr,nullptr,nullptr,true,true,16ull<<20);
   auto packet=fill::FillMembers::share(selected,[]{});
   page.release_query_storage();page.check();
   auto from_hover=fill::make_fill_region(packet->selection,physical.material,2u,facets,revision,scope.used_bytes,[]{});
   const auto expected=hash_cells(*from_hover);from_hover.reset();
   fill::FillBatchStats stats;
   auto cold=fill::build_fill_batch(page,1u,[&](size_t){return fill::FillBatchSeed{0u,bary};},2u,revision,nullptr,stats,[]{});
   demand(hash_cells(*cold)==expected&&cold->base_revision==revision,"growing source handoff/recompute exact keys diverged");
   previous_packet=std::move(packet);
  }
  demand(scope.valid&&scope.used_bytes==0u,"growing Page query retained private admission");
  std::cout<<"growth depth="<<depth<<" nodes="<<previous_nodes<<" ms="<<ms(query_begin)<<" peak="<<scope.peak_bytes<<std::endl;
 }
 previous_packet.reset();
}
