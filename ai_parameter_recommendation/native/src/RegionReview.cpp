#include "parameter_recommendation/Geometry.hpp"
#include "parameter_recommendation/EvidenceLedger.hpp"
#include <tbb/task_arena.h>
#include <tbb/parallel_for.h>
#include <tbb/blocked_range.h>
#include <algorithm>
#include <chrono>
#include <mutex>
#include <unordered_set>
namespace Creality { namespace ParameterRecommendation {
struct RegionExecutor::Impl { mutable tbb::task_arena arena;unsigned count;std::atomic<size_t> active{0},peak{0}; explicit Impl(unsigned threads):arena(int(threads)),count(threads){} };
RegionExecutor::RegionExecutor(unsigned threads) {if(threads<1 || threads>16)throw std::invalid_argument("Region threads must be 1 to 16");m_impl=std::make_unique<Impl>(threads);}
RegionExecutor::~RegionExecutor()=default;
unsigned RegionExecutor::threads() const{return m_impl->count;}
Json RegionExecutor::statistics() const{return {{"configured_threads",m_impl->count},{"peak_active_region_jobs",m_impl->peak.load()}};}
void RegionExecutor::execute(const std::function<void()>& work) const {m_impl->arena.execute(work);}
void RegionExecutor::for_each(size_t count,const std::function<void(size_t)>& work) const {execute([&]{tbb::parallel_for(tbb::blocked_range<size_t>(0,count,1),[&](const auto& range){for(size_t i=range.begin();i<range.end();++i){const auto active=m_impl->active.fetch_add(1)+1;auto peak=m_impl->peak.load();while(active>peak && !m_impl->peak.compare_exchange_weak(peak,active)){}struct ActiveGuard{std::atomic<size_t>& value;~ActiveGuard(){value.fetch_sub(1);}}guard{m_impl->active};work(i);}});});}
namespace {
double config(const Json& value,const char* key,double fallback){return value.value(key,fallback);}
bool
suspended_start(const Mesh& mesh,
                const Region& r,
                double layer,
                 double unsupported,
                 const Interrupt& stop)
{
  if (unsupported < .999 || r.area < .5)
    return false;
  double low = std::numeric_limits<double>::infinity(), high = -low;
  for (auto face : r.faces) {
    for (int k = 0; k < 3; ++k) {
      const auto v = mesh.faces[face][k];
      low = std::min(low, mesh.vertices[v].z());
      high = std::max(high, mesh.vertices[v].z());
    }
  }
  if (low - mesh.lower.z() <= layer || high - low > layer)
    return false;
  auto members = r.faces;
  std::sort(members.begin(), members.end());
  size_t boundary_count = 0;
  for (auto id : mesh.region_edges(r.faces, true, stop)) {
    const auto& e = mesh.edges[id];
    uint32_t other = 0;
    for (auto f : e.faces) {
      if (!std::binary_search(members.begin(), members.end(), f))
        other = f;
    }
    if (e.faces.size() != 2)
      return false;
    ++boundary_count;
    for (int k = 0; k < 3; ++k)
      if (mesh.vertices[mesh.faces[other][k]].z() < low - 1e-5)
        return false;
  }
  return boundary_count > 0;
}
using Checkpoint=std::function<void(const std::vector<Region>&,const char*)>;
std::vector<Region> review_region(const std::vector<Region>& input,
    const std::string& selected_stage,LayerSections& sections,
    const Mesh& mesh,const Json& context,const Json& assets,
    const SpatialQueries& spatial,const Interrupt& stop,const Checkpoint& checkpoint) {
    ObjectEvidence row;row.regions=input;const auto& cfg=assets.at("mesh");
    size_t active_begin=0,active_end=input.size();
    auto update=[&](const char* stage){checkpoint(row.regions,stage);};
    auto filter_stage = [&](const char* label, const auto& check) {
      if (selected_stage != label) return;
      std::vector<Region> next;
      const size_t old_size = row.regions.size();
      for (size_t at = 0; at < row.regions.size(); ++at) {
        const auto& input = row.regions[at];
        stop.check();
        if (at < active_begin || at >= active_end || input.required_by_morphology || input.pending + input.retained <= 1e-9) {
          next.push_back(input);
          continue;
        }
        auto result = check(input);
        Region original = input;
        original.checks[label] = result.evidence;
        if (selected_stage == "bridge" || selected_stage == "circular_extension" || selected_stage == "tip_morphology")
          original.evidence_stage = std::max(1u, original.evidence_stage);
        if (!result.verified) {
          original.checks["unresolved_filter"] = label;
          original.retained = 0;
          original.pending = original.area;
          // An incomplete proof cannot remove faces or establish retention.
          next.push_back(std::move(original));
          continue;
        }
        if (result.retain_region) {
          original.required_by_morphology = true;
          original.retained = original.area;
          original.pending = 0;
          original.evidence_stage = 3;
          original.stage = std::string(label) + "_retained";
          next.push_back(std::move(original));
          continue;
        }
        if (result.safe_faces.empty()) {
          next.push_back(std::move(original));
          continue;
        }
        std::vector<uint32_t> accepted, remaining;
        accepted.reserve(original.faces.size());
        remaining.reserve(original.faces.size());
        std::unordered_set<uint32_t> safe(result.safe_faces.begin(),
                                          result.safe_faces.end());
        for (auto f : original.faces)
          if (safe.count(f))
            accepted.push_back(f);
          else
            remaining.push_back(f);
        auto safe_regions =
          connected_regions_sparse(mesh, std::move(accepted), original.kind, stop);
        auto residual = connected_regions_sparse(mesh, std::move(remaining), original.kind, stop);
        for (auto& r : safe_regions) {
          r.pending = 0;
          r.evidence_stage = std::max(1u, original.evidence_stage);
          r.stage = std::string(label) + "_filtered";
          r.checks = original.checks;
          next.push_back(std::move(r));
        }
        for (auto& r : residual) {
          r.checks = original.checks;
          r.stage = original.stage;
          r.evidence_stage = original.evidence_stage;
          if (original.retained > 0 && !original.checks.contains("unresolved_filter")) {
            r.retained = r.area;
            r.pending = 0;
          }
          next.push_back(std::move(r));
        }
      }
      active_end = active_end + next.size() - old_size;
      row.regions = std::move(next);
      update(label);
    };
    try {
      filter_stage("tip_morphology", [&](const Region& r) {
        return r.kind == "tip" ? tip_morphology_filter(mesh,r,cfg,context,stop) : FilterResult{};
      });
      filter_stage("close_surface_support", [&](const Region& r) {
        // Confirmed tips are already terminal. Unmatched angular candidates
        // must receive the actual support checks instead of a kind-based skip.
        FilterResult result;
        std::vector<double> cumulative;
        double total = 0;
        for (auto f : r.faces) {
          total += mesh.areas[f];
          cumulative.push_back(total);
        }
        const size_t samples = std::min(
          r.faces.size(),
          size_t(config(cfg, "close_surface_support_samples_per_region", 10)));
        size_t supported = 0;
        const double gap = config(cfg, "close_surface_support_max_gap_mm", .3),
                     epsilon =
                       config(cfg, "close_surface_support_z_tolerance_mm", .03);
        for (size_t i = 0; i < samples; ++i) {
          stop.check();
          const auto pos = std::lower_bound(cumulative.begin(),
                                            cumulative.end(),
                                            (i + .5) * total / samples) -
                           cumulative.begin();
          const auto& p =
            mesh.centers[r.faces[std::min(size_t(pos), r.faces.size() - 1)]];
          bool hit = false;
          for (const auto& h :
               spatial.ray_hits(p + Vec3(0, 0, epsilon + 1e-7), Vec3(0, 0, -1)))
            if (h.first <= gap + epsilon + 1e-7 &&
                mesh.normals[h.second].z() > .2) {
              hit = true;
              break;
            }
          supported += hit;
        }
        const double share = samples ? double(supported) / samples : 0;
        result.evidence = { { "supported_area_share", share } };
        if (share >= config(cfg, "close_surface_support_min_share", .8))
          result.safe_faces = r.faces;
        return result;
      });
      filter_stage("bridge", [&](const Region& r) {
        return bridge_cover_filter(mesh, r, cfg, sections, stop);
      });
      filter_stage("thin_band_bridge", [&](const Region& r) {
        return thin_band_filter(mesh, r, cfg, context, sections, stop);
      });
      filter_stage("circular_extension", [&](const Region& r) {
        return circular_extension_filter(mesh, r, cfg, context, stop);
      });
      filter_stage("thin_supported", [&](const Region& r) {
        return thin_supported_filter(mesh, r, cfg, context, sections, stop);
      });
      filter_stage("local_slope", [&](const Region& r) {
        return local_slope_filter(
          mesh, r, cfg, context, spatial, sections, stop);
      });
      filter_stage("slope_layer", [&](const Region& r) {
        return slope_layer_filter(mesh, r, cfg, context, sections, stop);
      });
      filter_stage("narrow_side", [&](const Region& r) {
        return narrow_side_filter(mesh, r, cfg, sections, stop);
      });
      filter_stage("local_support", [&](const Region& r) {
        FilterResult result;
        const double share =
          spatial.unsupported_share(
                r.faces,
                config(cfg, "local_support_depth_mm", 2),
                config(cfg, "local_support_xy_per_z", .0874886635),
                size_t(
                  config(cfg, "local_support_filter_samples_per_region", 16)),
                stop);
        result.evidence = { { "unsupported_area_share", share } };
        if (share <=
            config(cfg, "local_support_filter_max_unsupported_share", .1))
          result.safe_faces = r.faces;
        return result;
      });
      filter_stage("progressive_closure", [&](const Region& r) {
        return layer_closure_filter(mesh, r, cfg, context, sections, stop);
      });
      if (selected_stage == "core_evidence") {
        for (auto& r : row.regions) {
          stop.check();
          if (r.required_by_morphology || r.pending + r.retained <= 1e-9 || r.checks.contains("unresolved_filter")) continue;
          const auto local = r.checks.value("local_support", Json::object());
          const double share = local.value("unsupported_area_share", 0.);
          r.suspended_start = suspended_start(mesh, r, context.value("layer_height_mm", .2), share, stop);
          // Core checks are not the end of the exclusion pipeline. Keep this
          // evidence provisional until supplemental checks have completed.
          r.retained = 0;
          r.pending = r.area;
          r.evidence_stage = 2;
          r.stage = "core_checks_pending_refinement";
          update("core_evidence");
        }
        return row.regions;
      }
      if (selected_stage != "core_finalize") return row.regions;
      for (size_t index = active_begin; index < active_end; ++index) {
        auto& r = row.regions[index];
        stop.check();
        if (r.required_by_morphology || r.pending + r.retained <= 1e-9)
          continue;
        const double share =
          spatial.unsupported_share(
                r.faces,
                config(cfg, "local_support_depth_mm", 2),
                config(cfg, "local_support_xy_per_z", .0874886635),
                size_t(
                  config(cfg, "local_support_filter_samples_per_region", 16)),
                stop);
        r.suspended_start =
          suspended_start(mesh, r, context.value("layer_height_mm", .2), share, stop);
        const auto partition =
          bridge_partial_partition(mesh, r, cfg, sections, stop);
        if (!partition.is_null()) {
          r.checks["planar_bridge_partition"] = partition;
          const double residual = partition.at("retained_area_mm2");
          // Source triangles and their anchor topology stay immutable.
          // Only the sidecar area account is reduced by a proven core.
          r.area = residual;
          r.retained = std::min(r.retained, residual);
          r.pending = std::min(r.pending, residual);
          if (residual <= 1e-9) {
            r.pending = 0;
            r.retained = 0;
            r.evidence_stage = 3;
            r.stage = "bridge_core_and_micro_residual_filtered";
            continue;
          }
        }
        if (r.checks.contains("unresolved_filter")) {
          r.retained = 0;
          r.pending = r.area;
          r.stage = "awaiting_refinement";
          continue;
        }
        const double threshold=cfg.value(r.kind=="tip"?"residual_internal_tip_threshold_mm2":"residual_internal_ordinary_threshold_mm2",r.kind=="tip"?2.:6.);
        const bool deferred=r.area<=threshold*cfg.value("residual_internal_threshold_ratio",2.);
        r.retained=deferred?0.:r.area;r.pending=deferred?r.area:0.;
        if (!deferred) r.evidence_stage = 3;
        if(deferred)r.checks["awaiting_global_internal_review"]=true;
        r.stage=deferred?"awaiting_global_internal_review":"core_checks_completed";
        const size_t samples =
          std::min(r.faces.size(),
                   size_t(config(cfg, "reachability_samples_per_region", 128)));
        size_t clear = 0;
        for (size_t i = 0; i < samples; ++i) {
          stop.check();
          const auto f = r.faces[i * r.faces.size() / samples];
          if (!spatial.blocked_to_bed(mesh.centers[f], mesh.lower.z(), .001))
            ++clear;
        }
        r.reachable = samples ? double(clear) / samples : 0.;
        update("core_checks_completed");
      }
    }catch(const Interrupted&){}catch(const std::exception& e){for(auto& r:row.regions)if(!r.required_by_morphology && r.pending+r.retained>0){r.checks["unresolved_filter"]=std::string("region_error: ")+e.what();r.retained=0;r.pending=r.area;}}
    return row.regions;
}
}
void review_region_jobs(ObjectEvidence& row,const Mesh& mesh,const Json& context,const Json& assets,const SpatialQueries& spatial,const Interrupt& stop,const Publish& publish,const Schedule& schedule,const std::shared_ptr<EvidenceLedger>& live) {
    const auto ledger=live?live:std::make_shared<EvidenceLedger>();
    ObjectEvidence base=row;std::vector<Region> seeds=std::move(base.regions);
    std::vector<std::vector<Region>> slots;
    std::vector<std::unique_ptr<LayerSections>> sections;
    std::vector<uint32_t> components;
    std::map<uint32_t,std::shared_ptr<const LayerSectionIndex>> indices;
    auto rebuild = [&] {
      slots.clear();sections.clear();components.clear();sections.resize(seeds.size());
    for(const auto& seed:seeds){
      slots.push_back({seed});
      uint32_t group=UINT32_MAX;
      if(mesh.component_faces.size()>1 && !seed.faces.empty()){
        const auto component=mesh.face_components[seed.faces.front()];
        if(std::all_of(seed.faces.begin(),seed.faces.end(),[&](auto f){return mesh.face_components[f]==component;}))group=component;
      }
      components.push_back(group);
    }
    };
    rebuild();
    std::mutex publication;auto last=Clock::now();
    Json phase_progress=Json::object();std::string current_stage;
    bool finalized=false,tips_prepared=false,tip_scanned=false;
    uint64_t ledger_epoch=0;
    auto reset_ledger=[&](const char* stage){auto meta=base;meta.stage=stage;meta.stage_progress=phase_progress;meta.tip_scan_complete=tip_scanned;meta.supplemental_complete=finalized;ledger->reset_regions(meta,slots);};
    reset_ledger(row.stage.c_str());
    auto snapshot=[&](const char* stage){auto result=base;result.regions.clear();for(const auto& parts:slots)result.regions.insert(result.regions.end(),parts.begin(),parts.end());result.stage=stage;result.stage_progress=phase_progress;result.tip_scan_complete=tip_scanned;result.supplemental_complete=finalized;result.complete=finalized&&result.tip_scan_complete&&std::all_of(result.regions.begin(),result.regions.end(),[](const auto& r){return r.pending<=1e-9;});recommend_object(result,context,assets);return result;};
    // Intermediate progress is already in the ledger. Copy the full regions
    // only at stage boundaries, where later geometry consumes that snapshot.
    auto emit=[&](const char* stage,bool force){std::lock_guard<std::mutex> lock(publication);if(!force && Clock::now()-last<std::chrono::milliseconds(50))return;if(force){row=snapshot(stage);publish(row);}else{auto meta=ledger->progress().metadata;meta.stage=stage;publish(meta);}last=Clock::now();};
    auto checkpoint=[&](size_t index,const std::vector<Region>& parts,const char* stage,bool finished){
      if(stop.requested())return;
      // Commit the one changed region BEFORE any full-snapshot/publication lock.
      // Stop reads this ledger even if publication is throttled or blocked.
      auto record=std::make_shared<const std::vector<Region>>(parts);
      if(!ledger->commit_region(index,std::move(record),ledger_epoch,stage,finished))return;
      std::lock_guard<std::mutex> lock(publication);slots[index]=parts;
      if(finished && phase_progress.contains(current_stage))phase_progress[current_stage]["completed"]=phase_progress[current_stage]["completed"].get<size_t>()+1;
      if(Clock::now()-last<std::chrono::milliseconds(50))return;
      auto value=ledger->progress().metadata;value.stage=stage;publish(value);last=Clock::now();
    };
    auto executor=stop.executor?stop.executor:std::make_shared<RegionExecutor>(2);
    // Python's stage barrier: finish the same proof across the surviving
    // regions before any region enters a later proof. Common checks precede
    // the specialised surface/section work; no physical test is removed.
    for(const char* stage:{"close_surface_support","bridge","circular_extension",
                           "tip_morphology","tip_close_surface_support","tip_bridge","tip_circular_extension",
                           "local_support","progressive_closure","core_evidence",
                           "thin_band_bridge","thin_supported","local_slope",
                           "slope_layer","narrow_side","core_finalize"}) {
      if(std::string(stage)=="tip_morphology"){
        emit(stage,true);if(schedule)schedule(row,stage);stop.check();
        prepare_tip_regions(row.regions,mesh,assets.at("mesh"),context,stop);
        for(auto& r:row.regions)if(r.kind=="tip" && r.area<=assets.at("mesh").value("minimum_tip_area_mm2",.2)){
          r.pending=0;r.evidence_stage=1;r.stage="below_candidate_area";
        }
        seeds=row.regions;rebuild();tips_prepared=true;reset_ledger(stage);
      }
      const std::string name(stage);
      const bool tip_only=name.rfind("tip_",0)==0;
      const std::string check=tip_only && name!="tip_morphology"?name.substr(4):name;
      std::vector<size_t> jobs;
      for(size_t i=0;i<slots.size();++i)
        if((tips_prepared || seeds[i].kind!="tip") && (!tip_only || seeds[i].kind=="tip") &&
           std::any_of(slots[i].begin(),slots[i].end(),[](const auto& r){return !r.required_by_morphology && r.pending+r.retained>1e-9;}))jobs.push_back(i);
      // Keep the largest representative, then prioritise decision value per
      // estimated face cost. No region is dropped to prove a negative.
      const size_t mandatory=jobs.empty()?slots.size():*std::max_element(jobs.begin(),jobs.end(),[&](auto a,auto b){return seeds[a].area<seeds[b].area;});
      std::stable_sort(jobs.begin(),jobs.end(),[&](auto a,auto b){
        if((a==mandatory)!=(b==mandatory))return a==mandatory;
        auto value=[&](size_t i){double area=0;size_t faces=0;for(const auto& r:slots[i]){area+=r.area;faces+=r.faces.size();}return std::min(4.,area/(seeds[i].kind=="tip"?2.:6.))/std::sqrt(double(std::max<size_t>(1,faces)));};
        return value(a)>value(b);
      });
      current_stage=stage;
      phase_progress[current_stage]={{"submitted",jobs.size()},{"completed",0},{"complete",jobs.empty()}};
      ledger_epoch=ledger->begin_stage(stage,jobs.size());
      const size_t batch=std::max<size_t>(1,executor->threads());
      for(size_t begin=0;begin<jobs.size();begin+=batch){
        emit(stage,begin==0);
        if(schedule)schedule(row,stage); // owner only, before entering TBB
        if(stop.requested())break;
        const size_t count=std::min(batch,jobs.size()-begin);
        // Shared immutable component indexes avoid duplicating a full mesh
        // index for every retained region. Per-region polygon caches survive.
        for(size_t offset=0;offset<count;++offset){
          const auto index=jobs[begin+offset];if(sections[index])continue;
          const auto group=components[index];
          const auto subset=group==UINT32_MAX?nullptr:&mesh.component_faces[group];
          if(!indices.count(group))indices[group]=LayerSections::build_index(mesh,stop,subset);
          sections[index]=std::make_unique<LayerSections>(mesh,stop,&spatial,subset,indices.at(group));
        }
        executor->for_each(count,[&](size_t offset){
          const size_t index=jobs[begin+offset];if(stop.requested())return;
          try{
            auto parts=review_region(slots[index],check,*sections[index],mesh,context,assets,spatial,stop,
              [&](const auto& current,const char* label){checkpoint(index,current,label,false);});
            checkpoint(index,parts,stage,true);
          }catch(const Interrupted&){}catch(const std::exception& e){
            auto parts=slots[index];for(auto& r:parts)if(r.pending>0)r.checks["unresolved_filter"]=std::string("region_error: ")+e.what();
            checkpoint(index,parts,"region_error",true);
          }
        });
      }
      phase_progress[current_stage]["complete"]=phase_progress[current_stage]["completed"]==jobs.size();
      ledger->finish_stage(ledger_epoch);emit(stage,true);
      if(stop.requested())break;
      if(name=="tip_morphology"){
        // Additional ridges are discovered after ordinary cheap proofs, just
        // as in Python; they remain pending until the tip/common checks run.
        add_ridge_regions(row.regions,mesh,assets.at("mesh"),context,spatial,stop);
        seeds=row.regions;tip_scanned=true;rebuild();reset_ledger(stage);
      }
    }
    row=snapshot("region_checks_completed");
    // Threshold-band internal-face review is a global decision. Keep small
    // candidates pending until this pass so partial publication cannot assert
    // a positive that the final signed-union check would subsequently remove.
    const auto& cfg=assets.at("mesh");double ordinary=0,tip=0;size_t count=0;
    for(const auto& r:row.regions)if(!r.required_by_morphology && (r.pending>0 || r.retained>0)){count+=r.faces.size();auto& maximum=r.kind=="tip"?tip:ordinary;maximum=std::max(maximum,r.area);}
    const double ratio=cfg.value("residual_internal_threshold_ratio",2.),ol=cfg.value("residual_internal_ordinary_threshold_mm2",6.),tl=cfg.value("residual_internal_tip_threshold_mm2",2.);
    const bool eligible=count<=size_t(cfg.value("residual_internal_max_faces",256)) && ordinary<=ol*ratio && tip<=tl*ratio && (ordinary>=ol/ratio || tip>=tl/ratio);
    try {
      if(schedule)schedule(row,"residual_internal");
      stop.check();
      std::vector<Region> final;
      for(const auto& original:row.regions){stop.check();if(!original.checks.value("awaiting_global_internal_review",false)){final.push_back(original);continue;}
        auto r=original;r.checks.erase("awaiting_global_internal_review");
        auto proof=eligible&&!r.checks.contains("planar_bridge_partition")?internal_face_filter(mesh,r,cfg,spatial,stop):FilterResult{};
        r.checks["residual_internal"]=proof.evidence;
        if(!proof.verified){r.retained=0;r.pending=r.area;r.checks["unresolved_filter"]="residual_internal";r.stage="awaiting_refinement";final.push_back(std::move(r));continue;}
        if(proof.safe_faces.empty()){r.retained=r.area;r.pending=0;r.evidence_stage=3;r.stage="core_checks_completed";final.push_back(std::move(r));continue;}
        std::unordered_set<uint32_t> safe(proof.safe_faces.begin(),proof.safe_faces.end());std::vector<uint32_t> kept,removed;kept.reserve(r.faces.size());removed.reserve(r.faces.size());for(auto f:r.faces)(safe.count(f)?removed:kept).push_back(f);
        for(auto part:connected_regions_sparse(mesh,std::move(removed),r.kind,stop)){part.pending=0;part.evidence_stage=3;part.checks=r.checks;part.stage="residual_internal_filtered";final.push_back(std::move(part));}
        for(auto part:connected_regions_sparse(mesh,std::move(kept),r.kind,stop)){part.pending=0;part.retained=part.area;part.evidence_stage=3;part.checks=r.checks;part.reachable=r.reachable;part.stage="core_checks_completed";final.push_back(std::move(part));}
      }
      row.regions=std::move(final);finalized=true;
    }catch(const Interrupted&){}
    row.supplemental_complete=finalized;
    row.complete=finalized&&row.tip_scan_complete&&std::all_of(row.regions.begin(),row.regions.end(),[](const auto& r){return r.pending<=1e-9;});recommend_object(row,context,assets);
    if(!stop.requested())ledger->replace_object(row);
}
}}
