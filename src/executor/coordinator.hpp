// Query both sources one interval at a time and merge their exact totals.
#pragma once
#include <set>
#include "executor/pg_source.hpp"
#include "planner/planner.hpp"

namespace fedsql {

struct Partial { int source, interval; std::string venue; Totals totals; };

// Count each (source, interval) once. Rank venues only after all partitions arrive.
class Merger {
 public:
  explicit Merger(int intervals) : intervals_(intervals) {}
  // Merge the whole partition or none of it. Return false for a duplicate.
  [[nodiscard]] bool complete(int source, int interval, const std::vector<Partial>& parts);
  std::vector<Ranked> finish() const;  // throws if any partition is missing
 private:
  int intervals_;
  std::set<std::pair<int, int>> done_;
  std::map<std::string, Totals> totals_;
};

struct PartitionTrace {
  int source = 0, interval = 0, attempts = 0;
  Plan plan{};
  std::optional<int64_t> scanned;
  int64_t returned = 0, matched = 0;
  FetchStats fetch;
  double local_ms = 0;
};

struct QueryResult {
  std::vector<Ranked> ranking;
  std::vector<PartitionTrace> trace;
  std::vector<Combo> combos;        // plan pair per interval
  double total_ms = 0, planning_ms = 0;
  double transition_ms = 0;         // switching time already included in total_ms
  int switches = 0;
  int64_t eligible_ids = 0;
  int64_t tracked_peak_bytes = 0;   // DuckDB buffers plus ID array copies, sampled when fullest
};

// Pick a plan for each source. For the first interval, `seen` is null.
using Policy = std::function<Combo(int interval, const IntervalObservation* seen)>;
Policy fixed_policy(Combo c);
// Call `log` on each decision. Set switching=false to keep the initial plans.
Policy planned_policy(Planner planner, int intervals, bool switching, std::function<void(const Decision&)> log);

struct RunOptions {
  std::function<SimDelay(int source, int interval, int attempt)> sim = [](int, int, int) { return SimDelay{}; };
  std::stop_token stop;
};

class Coordinator {
 public:
  // pg_dir holds one socket directory per source (0 and 1) and reader.pgpass.
  Coordinator(Manifest m, const std::string& pg_dir, const std::string& database);
  int64_t eligible_count(const std::string& category) const;
  // Throw on timeout, cancellation, source failure or memory limits. A partial ranking would be misleading.
  QueryResult run(const Query& q, const Policy& policy, const RunOptions& opt = {});
  const Manifest& manifest() const { return manifest_; }

 private:
  struct Partition { PartitionTrace trace; std::vector<Partial> partials; };
  Partition fetch_partition(const Query& q, int source, int interval, Plan plan, const std::string& ids,
                            const RunOptions& opt, std::stop_token stop);
  void aggregate_locally(const Query& q, Partition& p) const;
  int64_t engine_bytes() const;

  Manifest manifest_;
  int64_t engine_limit_ = 0;
  DuckDb db_;
  DuckConn local_;
  std::array<DuckConn, kSources> stage_;
  std::array<PgSource, kSources> sources_;
};

}  // namespace fedsql
