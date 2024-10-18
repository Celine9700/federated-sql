// Estimate cost and memory use. Only switch plans between intervals.
// Use doubles for timing and size estimates. Money and rankings use exact arithmetic.
#pragma once
#include <optional>
#include "core/types.hpp"

namespace fedsql {

inline constexpr int64_t kEngineReserveBytes = 8 << 20;  // join/aggregate hash tables inside DuckDB
// Set this margin before the held-out runs. Savings must cover both the switch and the margin.
inline constexpr double kMarginMs = 2.0, kMarginFraction = 0.10;

struct Stats {              // per source and interval
  double scanned = 0;       // trades in the interval
  double selectivity = 0;   // eligible share
  double groups = 0;        // venues with eligible volume
};

struct CostModel {
  struct PerPlan {
    std::vector<double> source;    // ms ~ {1, scanned, matched, ids}
    std::vector<double> local;     // ms ~ {1, returned}
    std::vector<double> response;  // bytes ~ {1, returned}
  };
  std::array<PerPlan, 3> plan;
  std::vector<double> request;                      // bytes ~ {1, ids}, for B and C
  std::vector<double> memory;                       // tracked bytes ~ {1, staged rows, ids}
  std::map<std::string, std::vector<double>> link;  // delay profile -> ms ~ {1, bytes}
  double switch_ms = 0;                             // measured transition cost
  std::map<std::string, Stats> stats;               // workload family -> calibration statistics

  void save(const std::string& path) const;
  static CostModel load(const std::string& path);
};

// Fit nonnegative coefficients by coordinate descent on relative error. Each y must be positive.
std::vector<double> fit_nonnegative(const std::vector<std::vector<double>>& x, const std::vector<double>& y);

struct Alternative {
  Combo combo{};
  double remaining_ms = 0;
  int64_t bytes = 0, peak_bytes = 0;  // bytes over the remaining intervals
  bool feasible = false;
};

struct Decision {
  int interval = 0;
  std::optional<Combo> from;
  Combo chosen{};
  double switch_cost_ms = 0, margin_ms = 0;
  std::vector<Alternative> alternatives;  // all nine combinations
  std::string reason;
};

struct Observation {  // one completed partition
  Plan plan{};
  std::optional<int64_t> scanned;  // only plan A sees every trade in the interval
  int64_t matched = 0, returned = 0;
  double path_ms = 0;              // source + link
};
using IntervalObservation = std::array<Observation, kSources>;

class Planner {
 public:
  Planner(const CostModel& m, const std::string& family, const std::string& profile, int64_t eligible_ids,
          int64_t budget_bytes);
  // Start with calibration data. Throw ResourceLimit if no plan fits.
  Decision initial(int intervals);
  // Use the last interval's measurements to decide whether to switch plans.
  Decision at_boundary(int next_interval, int intervals, const Combo& current, const IntervalObservation& seen);
  // Reject a requested plan if its estimated memory use exceeds the budget.
  void require_feasible(const Combo& c) const;

 private:
  Alternative predict(const Combo& c, int remaining) const;
  double path_ms(int source, Plan p, double scanned, double matched) const;
  std::vector<Alternative> all(int remaining) const;
  const Alternative& cheapest(const std::vector<Alternative>& alts) const;
  CostModel model_;
  std::vector<double> link_;
  double ids_;
  int64_t budget_;
  std::array<Stats, kSources> est_;
  std::array<double, kSources> scale_{1, 1};  // observed / predicted source path
};

}  // namespace fedsql
