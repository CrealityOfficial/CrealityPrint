#include "parameter_recommendation/Runtime.hpp"
#include "parameter_recommendation/EvidenceLedger.hpp"
#include <condition_variable>
#include <fstream>
#include <set>
#include <stdexcept>

namespace Creality {
namespace ParameterRecommendation {
struct Runtime::Task
{
  Json request, plan, context, signature, result = Json(),
                                          aliases = Json::object();
  fs::path folder, root;
  std::string state = "running", preparation_error, local_stop_reason;
  Interrupt interrupt;
  Clock::time_point created = Clock::now();
  std::thread worker;
  std::mutex mutex;
  std::condition_variable changed;
  std::vector<ObjectEvidence> rows;
  std::shared_ptr<std::atomic<bool>> accepting = std::make_shared<std::atomic<bool>>(true);
  std::vector<std::shared_ptr<EvidenceLedger>> ledgers;
  std::vector<Json> print_contexts;
  struct CheckpointProgress {
    uint64_t sequence = 0;
    size_t regions = 0, resolved_regions = 0;
    double retained_area = 0, pending_area = 0;
  };
  std::vector<CheckpointProgress> checkpoints;
  std::vector<bool> ready, active, done;
  std::vector<size_t> dispatch;
  std::vector<std::string> next_stage;
  std::vector<std::map<std::string, size_t>> stage_dispatches;
  bool sealed = false;
  void publish(size_t index, const ObjectEvidence& row)
  {
    auto preview=EvidenceLedger::metadata(row);
    std::unique_lock<std::mutex> lock(mutex);
    if (sealed || interrupt.requested())
      return;
    rows[index] = std::move(preview);
    auto& progress = checkpoints[index];
    ++progress.sequence;
    changed.notify_all();
  }
  void yield(size_t index, const char* stage)
  {
    // Owner-thread gate only: no TBB task or publication lock is held here.
    // Releasing admission at every chunk/stage restores Python's ready/resume
    // protocol without throwing away mesh arrays, sections or partial proofs.
    std::unique_lock<std::mutex> lock(mutex);
    if (sealed || interrupt.requested()) throw Interrupted();
    next_stage[index] = stage;
    active[index] = false;
    ready[index] = true;
    changed.notify_all();
    changed.wait(lock, [&] { return active[index] || interrupt.requested(); });
    if (interrupt.requested()) throw Interrupted();
  }
};
Runtime::Runtime(fs::path state, fs::path assets,unsigned threads)
  : m_root(fs::absolute(state))
  , m_executor(std::make_shared<RegionExecutor>(threads))
{
  fs::create_directories(m_root);
  m_assets = { { "mesh", read_json(assets / "mesh_analysis.v1.json") },
               { "recommendation",
                 read_json(assets / "support_rule_recommendation.v1.json") },
               { "node_rules", read_json(assets / "node_rules.v2.json") } };
}
Runtime::~Runtime()
{
  close();
}
std::shared_ptr<Runtime::Task>
Runtime::task(const std::string& id)
{
  const auto it = m_tasks.find(id);
  if (it == m_tasks.end())
    throw std::invalid_argument("Unknown local task ID");
  return it->second;
}
Json
Runtime::start(const Json& params)
{
  const auto request = normalize_request(params.at("request"));
  const auto plan = params.at("compute_plan");
  const auto context = params.at("local_context");
  if (plan != compute_plan(request))
    throw std::invalid_argument(
      "Compute plan differs from authorized request scope");
  if (context.at("schema_version") != "support_c_local_context.v2" ||
      context.at("identity") != identity(request))
    throw std::invalid_argument("Local context identity mismatch");
  const auto ids = request.at("support_context").at("target_instance_ids");
  if (!context.at("objects").is_array() ||
      context.at("objects").size() != ids.size())
    throw std::invalid_argument("Local object snapshot mismatch");
  std::set<std::string> given, expected;
  for (const auto& id : ids)
    expected.insert(id.get<std::string>());
  for (const auto& object : context["objects"])
    if (!given.insert(object.at("instance_id").get<std::string>()).second)
      throw std::invalid_argument("Duplicate local object ID");
  if (given != expected)
    throw std::invalid_argument("Local snapshot target mismatch");
  const auto options = context.at("local_algorithm_options");
  require_keys(
    options,
    { "support_remove_small_overhang", "support_on_build_plate_only" },
    { "support_remove_small_overhang", "support_on_build_plate_only" });
  for (const auto& v : options)
    if (!v.is_boolean())
      throw std::invalid_argument(
        "Actual local filter options must be Boolean");
  const auto root =
    fs::canonical(fs::u8path(context.at("snapshot_root").get<std::string>()));
  // Compute the captured snapshot. Legacy scene-guard fields remain accepted
  // as metadata; live software scene checks do not control this task.
  const auto id = identity(request).at("request_id").get<std::string>();
  const auto signature = digest(
    { { "request", request }, { "plan", plan }, { "context", context } });
  const auto existing = m_tasks.find(id);
  if (existing != m_tasks.end()) {
    if (existing->second->signature != signature)
      throw std::invalid_argument("Existing ID with changed input");
    return status(id);
  }
  auto t = std::make_shared<Task>();
  t->request = request;
  t->interrupt.executor=m_executor;
  t->plan = plan;
  t->context = context;
  t->signature = signature;
  t->root = root;
  t->folder = m_root / id;
  fs::create_directories(t->folder);
  if (!fs::create_directory(t->folder / "claim.lock"))
    throw std::invalid_argument(
      "Saved task exists; query original result, never recreate automatically");
  atomic_json(t->folder / "claim.json",
              { { "signature", signature }, { "automatic_retry", false } });
  atomic_json(t->folder / "request.json", request);
  atomic_json(t->folder / "compute_plan.json", plan);
  m_tasks.emplace(id, t);
  if (plan.at("mode") == "skip") {
    t->state = "skipped";
    return status(id);
  }
  t->interrupt.deadline = t->created + std::chrono::seconds(180);
  auto assets = m_assets;
  t->worker = std::thread([t, assets] {
    try {
      std::vector<Json> objects;
      std::map<std::string, std::string> verified;
      Json aliases = Json::object();
      const auto selected =
        t->plan.at("target_instance_ids").get<std::vector<std::string>>();
      for (const auto& object : t->context.at("objects")) {
        const auto oid = object.at("instance_id").get<std::string>();
        if (std::find(selected.begin(), selected.end(), oid) == selected.end())
          continue;
        auto row = object;
        row["print_context"] = object.value("print_context", Json::object());
        row["print_context"].update(effective_parameters(t->request, oid));
        row["print_context"]["layer_height_mm"] =
          t->request.at("context").at("layer_height_mm");
        for (auto i = t->context.at("local_algorithm_options").begin();
             i != t->context.at("local_algorithm_options").end();
             ++i)
          if (!row["print_context"].contains(i.key()))
            row["print_context"][i.key()] = i.value();
        if (row.contains("verified_geometry_identity") &&
            (row["verified_geometry_identity"].is_object() ||
             row["verified_geometry_identity"].is_string()) &&
            !row["verified_geometry_identity"].empty()) {
          const auto key =
            digest({ { "identity", row["verified_geometry_identity"] },
                     { "context", row["print_context"] },
                     { "layer_height_mm",
                       t->request.at("context").at("layer_height_mm") } });
          if (verified.count(key)) {
            aliases[oid] = verified.at(key);
            continue;
          }
          verified[key] = oid;
        }
        objects.push_back(std::move(row));
      }
      {
        std::lock_guard<std::mutex> lock(t->mutex);
        if(t->sealed || t->interrupt.requested() || !t->accepting->load())return;
        t->aliases = aliases;
        t->rows.resize(objects.size());
        t->ledgers.resize(objects.size());
        t->print_contexts.resize(objects.size());
        t->checkpoints.resize(objects.size());
        t->ready.assign(objects.size(), false);
        t->active.assign(objects.size(), false);
        t->done.assign(objects.size(), false);
        t->dispatch.assign(objects.size(), 0);
        t->next_stage.assign(objects.size(), "mesh_loading");
        t->stage_dispatches.resize(objects.size());
        for (size_t i = 0; i < objects.size(); ++i) {
          t->rows[i].instance_id = objects[i].at("instance_id");
          t->rows[i].total_faces = t->request.at("objects")
                                     .at(t->rows[i].instance_id)
                                     .at("triangle_count");
          t->ledgers[i]=std::make_shared<EvidenceLedger>(t->accepting,t->rows[i]);
          t->print_contexts[i]=objects[i].at("print_context");
        }
      }
      std::vector<std::thread> workers;
      struct JoinGuard
      {
        std::shared_ptr<Task> task;
        std::vector<std::thread>& workers;
        ~JoinGuard()
        {
          bool pending = false;
          for (auto& w : workers)
            pending |= w.joinable();
          if (pending) {
            task->interrupt.cancel = true;
            task->changed.notify_all();
            for (auto& w : workers)
              if (w.joinable())
                w.join();
          }
        }
      } join_guard{ t, workers };
      for (size_t index = 0; index < objects.size(); ++index)
        workers.emplace_back([t, assets, object = objects[index], index] {
          ObjectEvidence evidence;
          evidence.instance_id = object.at("instance_id");
          try {
            const auto snapshot = fs::canonical(
              fs::u8path(object.at("snapshot").get<std::string>()));
            if (!within(snapshot, t->root))
              throw std::invalid_argument("Snapshot outside registered root");
            evidence = analyze_object(
              snapshot,
              evidence.instance_id,
              t->request.at("objects")
                .at(evidence.instance_id)
                .at("triangle_count"),
              object.at("print_context"),
              assets,
              t->interrupt,
              [&](const auto& value) { t->publish(index, value); },
              [&](const auto&, const char* stage) { t->yield(index, stage); },
              t->ledgers[index]);
          } catch (const std::exception& error) {
            evidence.error = error.what();
            evidence.stage = "geometry_error";
          }
          {
            std::lock_guard<std::mutex> lock(t->mutex);
            if (!t->sealed)
              t->rows[index] = EvidenceLedger::metadata(evidence);
            t->active[index] = false;
            t->ready[index] = false;
            t->done[index] = true;
          }
          t->changed.notify_all();
        });
      {
        std::unique_lock<std::mutex> lock(t->mutex);
        while (!std::all_of(t->done.begin(), t->done.end(), [](bool v) {
          return v;
        }) && !t->interrupt.requested()) {
          size_t active = std::count(t->active.begin(), t->active.end(), true);
          while (active < 2) {
            size_t chosen = objects.size();
            for (size_t i = 0; i < objects.size(); ++i)
              if (t->ready[i] &&
                  (chosen == objects.size() || scheduling_precedes(
                    t->rows[i].scan_complete, scheduling_priority(t->next_stage[i]),
                    t->dispatch[i], t->rows[i].candidate_area, t->rows[i].total_faces,
                    t->rows[chosen].scan_complete,
                    scheduling_priority(t->next_stage[chosen]),
                    t->dispatch[chosen], t->rows[chosen].candidate_area,
                    t->rows[chosen].total_faces)))
                chosen = i;
            if (chosen == objects.size())
              break;
            // Do not spend admission on detailed work while any live object
            // still needs its initial scan. Later, a rare/expensive phase also
            // waits for all live lower-priority phases, including active ones.
            bool earlier_pending = false;
            for (size_t i = 0; i < objects.size(); ++i)
              if (!t->done[i] && i != chosen) {
                earlier_pending |= t->rows[chosen].scan_complete &&
                                   !t->rows[i].scan_complete;
                earlier_pending |= t->rows[chosen].scan_complete &&
                                   t->rows[i].scan_complete &&
                  scheduling_priority(t->next_stage[i]) <
                  scheduling_priority(t->next_stage[chosen]);
              }
            if (earlier_pending) break;
            t->ready[chosen] = false;
            t->active[chosen] = true;
            ++t->dispatch[chosen];
            ++t->stage_dispatches[chosen][t->next_stage[chosen]];
            ++active;
            t->changed.notify_all();
          }
          t->changed.wait_for(lock, std::chrono::milliseconds(20));
        }
        if (Clock::now() >= t->interrupt.deadline &&
            !t->interrupt.stop.load()) {
          // A local work limit cannot cancel the overall recommendation.
          // Preserve the ledger for the caller's normal stop/result request.
          t->interrupt.stop = true;
          t->local_stop_reason = "local_runtime_deadline";
        }
        t->changed.notify_all();
      }
      for (auto& worker : workers)
        if (worker.joinable())
          worker.join();
    } catch (const std::exception& e) {
      std::lock_guard<std::mutex> lock(t->mutex);
      t->preparation_error = e.what();
    }
  });
  return status(id);
}
Json
Runtime::status(const std::string& id)
{
  auto t = task(id);
  std::lock_guard<std::mutex> lock(t->mutex);
  Json progress = Json::object();
  size_t completed = 0;
  for (size_t index = 0; index < t->rows.size(); ++index) {
    const auto live=t->ledgers[index]->progress();
    const auto& row=live.metadata;
    completed += row.complete;
    progress[row.instance_id] = {
      { "stage", row.stage },
      { "scheduler_state", t->done[index] ? "finished" :
          t->active[index] ? "computing" : t->ready[index] ? "queued" : "preparing" },
      { "checkpoint_sequence", live.sequence },
      { "stage_dispatches", t->stage_dispatches[index] },
      { "next_stage", t->next_stage[index] },
      { "stage_priority", scheduling_priority(t->next_stage[index]) },
      { "stage_progress", row.stage_progress },
      { "refinement", {
          { "regions", live.regions },
          { "resolved_regions", live.resolved },
          { "eligible_retained_mm2", live.retained },
          { "eligible_pending_mm2", live.pending } } },
      { "quick",
        { { "scanned_faces", row.scanned_faces },
          { "total_faces", row.total_faces },
          { "scan_complete", row.scan_complete },
          { "candidate_area_mm2", row.candidate_area },
          { "candidate_is_not_demand", true } } }
    };
  }
  auto out = identity(t->request);
  out.update(
    { { "local_task_id", id },
      { "state", t->state },
      { "local_stop_reason", t->local_stop_reason.empty() ? Json() : Json(t->local_stop_reason) },
      { "mode", t->plan.at("mode") },
      { "target_instance_ids", t->plan.at("target_instance_ids") },
      { "preparation_error",
        t->preparation_error.empty() ? Json() : Json(t->preparation_error) },
      { "progress",
        { { "done", completed },
           { "finished_jobs", std::count(t->done.begin(), t->done.end(), true) },
           { "active_objects", std::count(t->active.begin(), t->active.end(), true) },
          { "instances", t->rows.size() },
          { "geometry_finished",
            !t->done.empty() && std::all_of(t->done.begin(),
                                            t->done.end(),
                                            [](bool v) { return v; }) },
          { "objects", progress } } },
      { "elapsed_ms",
        std::chrono::duration<double, std::milli>(Clock::now() - t->created)
          .count() },
      { "AI_calls", 0 } });
  return out;
}
Json
Runtime::stop(const Json& params)
{
  const auto id = params.at("local_task_id").get<std::string>();
  auto t = task(id);
  if (params.at("stop_event_id") != stop_id(t->request))
    throw std::invalid_argument("Stop event belongs to another request");
  // Close the record gate before waiting for a preview publication lock.
  // In-flight short ledger commits finish; unfinished geometry is not joined.
  t->accepting->store(false);
  t->interrupt.stop = true;
  t->changed.notify_all();
  std::lock_guard<std::mutex> lock(t->mutex);
  if (!t->result.is_null())
    return t->result;
  if (t->state != "running" && t->state != "skipped")
    throw std::invalid_argument("Task is terminal: " + t->state);
  const auto begin = Clock::now();
  t->sealed = true;
  t->interrupt.stop = true;
  t->changed.notify_all();
  auto result =
    unavailable(t->request, "unavailable", "preparation_not_ready_at_stop");
  if (t->plan.at("mode") == "skip")
    result = unavailable(t->request, "skipped", t->plan.at("reason"));
  else {
    std::vector<FrozenEvidence> frozen;
    frozen.reserve(t->ledgers.size());
    for(const auto& ledger:t->ledgers)frozen.push_back(ledger->freeze());
    std::vector<ObjectEvidence> rows;
    rows.reserve(frozen.size());
    Json audit=Json::array();
    auto completed=[](const Json& phases){size_t n=0;for(const auto& p:phases)n+=p.value("completed",size_t(0));return n;};
    for(size_t i=0;i<frozen.size();++i){
      const auto& p=frozen[i].progress;
      rows.push_back(frozen[i].materialize(t->print_contexts[i],m_assets,true));
      audit.push_back({{"instance_id",p.metadata.instance_id},{"ledger_sequence",p.sequence},
        {"region_updates",p.region_updates},{"completed_region_commits",p.completed_commits},
        {"published_completed_jobs",completed(t->rows[i].stage_progress)},
        {"sealed_completed_jobs",completed(p.metadata.stage_progress)},
        {"full_preview_publications",t->checkpoints[i].sequence}});
    }
    if(rows.empty()){
      // A stop can beat asynchronous task setup. Return a bound low-evidence
      // estimate for each authorized object; never wait for mesh preparation.
      for(const auto& oid:t->plan.at("target_instance_ids")){
        ObjectEvidence row;row.instance_id=oid.get<std::string>();
        row.total_faces=t->request.at("objects").at(row.instance_id).at("triangle_count");
        const auto& dimensions=t->request.at("objects").at(row.instance_id).at("dimensions_mm");
        row.footprint=dimensions.at(0).get<double>()*dimensions.at(1).get<double>();
        row.error=t->preparation_error;
        recommend_object(row,effective_parameters(t->request,row.instance_id),m_assets);
        rows.push_back(std::move(row));
      }
    }
    atomic_json(t->folder/"stop_ledger_audit.json",audit);
    for (auto alias = t->aliases.begin(); alias != t->aliases.end(); ++alias) {
      const auto it =
        std::find_if(rows.begin(), rows.end(), [&](const auto& r) {
          return r.instance_id == alias.value();
        });
      if (it != rows.end()) {
        auto row = *it;
        row.instance_id = alias.key();
        rows.push_back(std::move(row));
      }
    }
    const auto summary =
      aggregate_objects(t->request, t->plan, rows, t->aliases, m_assets);
    result.update(summary);
    result["status"] = summary.at("computation").at("all_complete").get<bool>()
                         ? "complete"
                         : "partial";
    result["algorithm_version"] = AlgorithmVersion;
    result["computed_instance_ids"] = t->plan.at("target_instance_ids");
    if(frozen.empty())result["computation"]["reason"]="preparation_not_ready_at_stop";
  }
  result["computation"]["stop_return_ms"] =
    std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
  if (!t->local_stop_reason.empty())
    result["computation"]["reason"] = t->local_stop_reason;
  validate_local(result, t->request);
  atomic_json(t->folder / "local_result.json", result);
  t->result = result;
  t->state = "completed";
  // Sealed tasks retain the compact response and progress, not all face
  // indices/check dictionaries from every previous recommendation.
  for (auto& row : t->rows)
    std::vector<Region>().swap(row.regions);
  for(const auto& ledger:t->ledgers){ledger->seal();ledger->release_records();}
  return result;
}
Json
Runtime::cancel(const Json& params)
{
  const auto id = params.at("local_task_id").get<std::string>();
  auto t = task(id);
  {
    std::lock_guard<std::mutex> lock(t->mutex);
    if (t->result.is_null())
      t->local_stop_reason = params.value("reason", std::string("local_cleanup_requested"));
  }
  // Keep the legacy method for callers, but scope it to local work. Seal and
  // return usable evidence through the same path as a normal stop; never emit
  // a recommendation-level cancel command or a canceled terminal response.
  const auto result = stop({{"local_task_id",id},{"stop_event_id",stop_id(t->request)},
                             {"reason","local_cleanup_requested"}});
  atomic_json(t->folder/"local_stop.json",{{"scope","local_calculation_only"},
    {"reason",params.value("reason",std::string("local_cleanup_requested"))},
    {"status",result.at("status")}});
  auto response = status(id);
  response["local_result"] = result;
  return response;
}
void
Runtime::close()
{
  for (auto& item : m_tasks) {
    auto& t = *item.second;
    {
      std::lock_guard<std::mutex> lock(t.mutex);
      t.accepting->store(false);
      t.interrupt.cancel = true;
      for(const auto& ledger:t.ledgers)ledger->seal();
      t.changed.notify_all();
    }
    if (t.worker.joinable())
      t.worker.join();
  }
}
Json
Runtime::dispatch(const std::string& method, const Json& params)
{
  const std::map<std::string, std::vector<std::string>> fields = {
    { "capabilities", {} },
    { "start", { "request", "compute_plan", "local_context" } },
    { "get_status", { "local_task_id" } },
    { "stop_and_recommend", { "local_task_id", "stop_event_id", "reason" } },
    { "cancel", { "local_task_id", "reason" } },
    { "close", {} }
  };
  const auto it = fields.find(method);
  if (it == fields.end())
    throw std::invalid_argument(
      "Unsupported method; no AI candidate or local fusion accepted");
  require_keys(params, it->second);
  if (method == "capabilities")
    return {
      { "protocol", Protocol },
      { "algorithm_version", AlgorithmVersion },
      { "cloud_AI", false },
      { "local_fusion", false },
      { "runtime", "cpp17" },
      { "region_threads", m_executor->threads() },
      { "max_active_objects", 2 },
      { "implementation_status", "migration_in_progress" },
      { "methods",
        { "start", "get_status", "stop_and_recommend", "cancel", "close" } }
    };
  if (method == "start")
    return start(params);
  if (method == "get_status")
    return status(params.at("local_task_id"));
  if (method == "stop_and_recommend")
    return stop(params);
  if (method == "cancel")
    return cancel(params);
  close();
  return { { "closed", true }, { "AI_calls", 0 } };
}
int
serve(std::istream& input, std::ostream& output, Runtime& runtime)
{
  std::string line;
  while (std::getline(input, line)) {
    Json request, id = nullptr, response;
    try {
      if (line.size() > 64 * 1024 * 1024)
        throw std::invalid_argument("RPC exceeds 64 MiB");
      request = Json::parse(line);
      require_keys(request,
                   { "jsonrpc", "id", "method", "params" },
                   { "jsonrpc", "id", "method" });
      id = request.at("id");
      if (request.at("jsonrpc") != "2.0")
        throw std::invalid_argument("Expected JSON-RPC 2.0");
      if (!id.is_string() && !id.is_number_integer())
        throw std::invalid_argument("RPC ID must be string or integer");
      const auto result = runtime.dispatch(
        request.at("method"), request.value("params", Json::object()));
      response = { { "jsonrpc", "2.0" }, { "id", id }, { "result", result } };
    } catch (const std::exception& e) {
      response = { { "jsonrpc", "2.0" },
                   { "id", id },
                   { "error",
                     { { "code", -32602 },
                       { "message", e.what() },
                       { "data", { { "automatic_retry", false } } } } } };
    }
    output << response.dump() << '\n' << std::flush;
    if (!output)
      break;
    if (request.is_object() && request.contains("method") &&
        request["method"].is_string() && request["method"] == "close" &&
        response.contains("result"))
      break;
  }
  runtime.close();
  return 0;
}
}
}
