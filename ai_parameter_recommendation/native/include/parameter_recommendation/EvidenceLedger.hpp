#pragma once
#include "Geometry.hpp"

namespace Creality { namespace ParameterRecommendation {

struct EvidenceLedgerProgress {
  ObjectEvidence metadata;
  uint64_t sequence = 0, region_updates = 0, completed_commits = 0;
  size_t regions = 0, resolved = 0;
  double retained = 0, pending = 0;
};

struct FrozenEvidence {
  EvidenceLedgerProgress progress;
  std::vector<std::shared_ptr<const std::vector<Region>>> slots;
  ObjectEvidence materialize(const Json& context, const Json& assets,
                             bool recommendation_only = false) const;
};

// Completed records are independent of full snapshot publication. No method
// calls geometry, a publisher or the task mutex while holding this mutex.
class EvidenceLedger {
public:
  explicit EvidenceLedger(std::shared_ptr<std::atomic<bool>> accepting = {},
                          const ObjectEvidence& initial = {});
  bool replace_object(const ObjectEvidence& row);
  bool reset_regions(const ObjectEvidence& metadata,
                     const std::vector<std::vector<Region>>& slots);
  uint64_t begin_stage(const std::string& stage, size_t submitted);
  bool commit_region(size_t index,
                     std::shared_ptr<const std::vector<Region>> parts,
                     uint64_t epoch, const std::string& label, bool finished);
  void finish_stage(uint64_t epoch);
  EvidenceLedgerProgress progress() const;
  FrozenEvidence freeze();
  void seal();
  void release_records();
  static ObjectEvidence metadata(const ObjectEvidence& row);

private:
  struct Totals { size_t regions = 0, resolved = 0; double retained = 0, pending = 0; };
  static Totals totals(const std::vector<Region>& parts);
  mutable std::mutex m_mutex;
  std::shared_ptr<std::atomic<bool>> m_accepting;
  bool m_closed = false;
  uint64_t m_epoch = 0;
  std::string m_stage;
  EvidenceLedgerProgress m_progress;
  std::vector<std::shared_ptr<const std::vector<Region>>> m_slots;
  std::vector<Totals> m_totals;
  std::vector<bool> m_finished;
  bool writable() const;
};

}}
