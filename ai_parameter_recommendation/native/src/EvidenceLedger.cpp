#include "parameter_recommendation/EvidenceLedger.hpp"
#include <stdexcept>

namespace Creality { namespace ParameterRecommendation {

ObjectEvidence EvidenceLedger::metadata(const ObjectEvidence& r)
{
  ObjectEvidence o;
  o.instance_id=r.instance_id; o.stage=r.stage; o.error=r.error;
  o.scanned_faces=r.scanned_faces; o.total_faces=r.total_faces;
  o.footprint=r.footprint; o.candidate_area=r.candidate_area;
  o.scan_complete=r.scan_complete; o.tip_scan_complete=r.tip_scan_complete;
  o.supplemental_complete=r.supplemental_complete; o.complete=r.complete;
  o.gravity_triggered=r.gravity_triggered; o.stage_progress=r.stage_progress;
  return o;
}

EvidenceLedger::Totals EvidenceLedger::totals(const std::vector<Region>& parts)
{
  Totals s; s.regions=parts.size();
  for (const auto& r:parts) { s.resolved+=r.pending<=1e-9; s.retained+=r.retained; s.pending+=r.pending; }
  return s;
}

EvidenceLedger::EvidenceLedger(std::shared_ptr<std::atomic<bool>> accepting,
                               const ObjectEvidence& initial)
  :m_accepting(accepting?std::move(accepting):std::make_shared<std::atomic<bool>>(true))
{
  // Identity is initialized even when stop has already closed the shared gate
  // during task setup. It is binding metadata, not computed evidence.
  m_progress.metadata=metadata(initial);
}

bool EvidenceLedger::writable() const { return !m_closed && m_accepting->load(); }

bool EvidenceLedger::replace_object(const ObjectEvidence& row)
{
  if(!m_accepting->load())return false;
  auto meta=metadata(row);
  auto parts=std::make_shared<const std::vector<Region>>(row.regions);
  const auto sum=totals(*parts);
  std::vector<std::shared_ptr<const std::vector<Region>>> values{std::move(parts)};
  std::vector<Totals> sums{sum};
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!writable()) return false;
  m_progress.metadata=std::move(meta); ++m_progress.sequence; ++m_epoch;
  m_progress.regions=sum.regions; m_progress.resolved=sum.resolved;
  m_progress.retained=sum.retained; m_progress.pending=sum.pending;
  m_slots.swap(values); m_totals.swap(sums); m_finished.assign(1,false);
  return true;
}

bool EvidenceLedger::reset_regions(const ObjectEvidence& row,
                                   const std::vector<std::vector<Region>>& slots)
{
  if(!m_accepting->load())return false;
  auto meta=metadata(row);
  std::vector<std::shared_ptr<const std::vector<Region>>> values;
  std::vector<Totals> sums; Totals total;
  values.reserve(slots.size()); sums.reserve(slots.size());
  for (const auto& parts:slots) {
    values.push_back(std::make_shared<const std::vector<Region>>(parts));
    auto s=totals(parts); sums.push_back(s);
    total.regions+=s.regions; total.resolved+=s.resolved;
    total.retained+=s.retained; total.pending+=s.pending;
  }
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!writable()) return false;
  m_progress.metadata=std::move(meta); ++m_progress.sequence; ++m_epoch;
  m_progress.regions=total.regions; m_progress.resolved=total.resolved;
  m_progress.retained=total.retained; m_progress.pending=total.pending;
  m_slots.swap(values); m_totals.swap(sums); m_finished.assign(slots.size(),false);
  return true;
}

uint64_t EvidenceLedger::begin_stage(const std::string& stage,size_t submitted)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!writable()) return 0;
  ++m_epoch; ++m_progress.sequence; m_stage=stage;
  m_progress.metadata.stage=stage;
  m_progress.metadata.stage_progress[stage]={{"submitted",submitted},{"completed",0},{"complete",submitted==0}};
  m_finished.assign(m_slots.size(),false);
  return m_epoch;
}

bool EvidenceLedger::commit_region(size_t index,
                                    std::shared_ptr<const std::vector<Region>> parts,
                                    uint64_t epoch,const std::string& label,bool finished)
{
  if(!m_accepting->load())return false;
  if(!parts)throw std::invalid_argument("Null region ledger record");
  const auto sum=totals(*parts);
  std::shared_ptr<const std::vector<Region>> previous;
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!writable() || !epoch || epoch!=m_epoch) return false;
  if (index>=m_slots.size()) throw std::out_of_range("Region ledger slot");
  // A duplicated completion must neither double-count nor replace its record.
  if (m_finished[index]) return true;
  const auto old=m_totals[index];
  m_progress.regions=m_progress.regions-old.regions+sum.regions;
  m_progress.resolved=m_progress.resolved-old.resolved+sum.resolved;
  m_progress.retained+=sum.retained-old.retained;
  m_progress.pending+=sum.pending-old.pending;
  previous.swap(m_slots[index]); m_slots[index]=std::move(parts); m_totals[index]=sum;
  ++m_progress.sequence; ++m_progress.region_updates;
  m_progress.metadata.stage=label;
  if (finished) {
    m_finished[index]=true; ++m_progress.completed_commits;
    auto& p=m_progress.metadata.stage_progress[m_stage];
    p["completed"]=p["completed"].get<size_t>()+1;
    p["complete"]=p["completed"]==p["submitted"];
  }
  return true;
}

void EvidenceLedger::finish_stage(uint64_t epoch)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!writable() || epoch!=m_epoch) return;
  auto& p=m_progress.metadata.stage_progress[m_stage];
  p["complete"]=p["completed"]==p["submitted"];
  ++m_progress.sequence;
}

EvidenceLedgerProgress EvidenceLedger::progress() const
{ std::lock_guard<std::mutex> lock(m_mutex); return m_progress; }

FrozenEvidence EvidenceLedger::freeze()
{
  // The shared gate defines one cutoff across all objects. An accepted commit
  // already holding a ledger mutex finishes its short record update first.
  m_accepting->store(false);
  std::lock_guard<std::mutex> lock(m_mutex);
  m_closed=true;
  return {m_progress,m_slots};
}

void EvidenceLedger::seal()
{
  m_accepting->store(false);
  std::lock_guard<std::mutex> lock(m_mutex); m_closed=true;
}

void EvidenceLedger::release_records()
{
  std::vector<std::shared_ptr<const std::vector<Region>>> previous;
  std::vector<Totals> old_totals;std::vector<bool> old_finished;
  std::lock_guard<std::mutex> lock(m_mutex);
  if(m_closed) { m_slots.swap(previous); m_totals.swap(old_totals); m_finished.swap(old_finished); }
}

ObjectEvidence FrozenEvidence::materialize(const Json& context,const Json& assets,
                                            bool recommendation_only) const
{
  auto row=progress.metadata;
  row.regions.reserve(progress.regions);
  for (const auto& parts:slots) {
    if(!recommendation_only){row.regions.insert(row.regions.end(),parts->begin(),parts->end());continue;}
    // Recommendation and its wire evidence use this scalar ledger, never the
    // source face IDs or per-filter construction dictionaries. Keep the full
    // immutable records alive in the frozen view without cloning those arrays.
    for(const auto& r:*parts){
      Region s;s.kind=r.kind;s.stage=r.stage;s.area=r.area;s.raw_area=r.raw_area;
      s.retained=r.retained;s.pending=r.pending;s.height_p90=r.height_p90;
      s.resultant=r.resultant;s.spread=r.spread;s.reachable=r.reachable;
      s.suspended_start=r.suspended_start;s.evidence_stage=r.evidence_stage;
      s.required_by_morphology=r.required_by_morphology;
      row.regions.push_back(std::move(s));
    }
  }
  recommend_object(row,context,assets);
  return row;
}

}}
