// Rank venues by fee rate using both PostgreSQL sources and the Parquet catalog.
#include <csignal>
#include <format>
#include <iostream>
#include <thread>
#include "executor/coordinator.hpp"

using namespace fedsql;
namespace {

constexpr const char* kUsage =
    "usage: fedsql --pg STATE_DIR --data DATASET_DIR --db NAME [--plan A|B|C|static|adaptive]\n"
    "  [--start UTC] [--end UTC] [--category target] [--currency USD] [--intervals 8] [--memory-mib 512]\n"
    "  [--timeout-ms 60000] [--attempts 3] [--delay none|low|high (simulated)]\n"
    "  [--model FILE --family NAME]  required for static and adaptive\n"
    "  [--csv 1]  exact totals only   [--naive 1]  also show the wrong simple mean of trade rates\n";

struct Args {
  std::map<std::string, std::string> kv;
  std::string get(const std::string& k, const std::string& fallback) const {
    const auto it = kv.find(k);
    return it == kv.end() ? fallback : it->second;
  }
  std::string need(const std::string& k) const {
    if (!kv.contains(k)) throw InvalidInput("missing --" + k + "\n" + kUsage);
    return kv.at(k);
  }
};

Args parse(int argc, char** argv) {
  static const std::set<std::string> known{"pg", "data", "db", "plan", "start", "end", "category", "currency", "intervals",
                                           "memory-mib", "timeout-ms", "attempts", "delay", "model", "family", "csv", "naive"};
  Args a;
  for (int i = 1; i < argc; i += 2) {
    const std::string k = argv[i];
    if (!k.starts_with("--") || !known.contains(k.substr(2)) || i + 1 >= argc) throw InvalidInput(kUsage);
    a.kv[k.substr(2)] = argv[i + 1];
  }
  return a;
}

void print_decision(const Decision& d) {
  std::cout << std::format("  before interval {}: {} -> {}  {}\n", d.interval, d.from ? combo_name(*d.from) : "--",
                           combo_name(d.chosen), d.reason);
  for (const auto& a : d.alternatives)
    std::cout << std::format("      {} predicted {:9.2f} ms  {:>10} bytes  peak {:>10}{}\n", combo_name(a.combo),
                             a.remaining_ms, a.bytes, a.peak_bytes, a.feasible ? "" : "  over budget");
}

// Wrong on purpose. A one-cent trade gets the same vote as a million-dollar trade.
void print_naive(const Manifest& m, const Query& q) {
  const DuckDb db;
  const std::vector<std::string> p{m.dir + "/source0.csv", m.dir + "/source1.csv", m.dir + "/catalog.csv", q.category,
                                   std::to_string(q.start), std::to_string(q.end)};
  std::cout << "WRONG simple mean of per-trade rates (ignores trade size):\n";
  for (const auto& r : DuckConn(db).rows(
           "SELECT venue, printf('%.4f', avg(10000.0 * fee_cents / value_cents)) FROM (SELECT * FROM read_csv($1) UNION ALL "
           "SELECT * FROM read_csv($2)) JOIN read_csv($3) USING (instrument_id) WHERE category = $4 AND "
           "epoch_us(traded_at::TIMESTAMPTZ) >= $5::BIGINT AND epoch_us(traded_at::TIMESTAMPTZ) < $6::BIGINT "
           "GROUP BY venue ORDER BY avg(10000.0 * fee_cents / value_cents), venue", p))
    std::cout << std::format("  {:<8} {} bps\n", r[0], r[1]);
}

int run(int argc, char** argv, std::stop_token stop) {
  const Args a = parse(argc, argv);
  const auto m = load_manifest(a.need("data"));
  Query q{.start = a.kv.contains("start") ? parse_utc(a.kv.at("start")) : m.start,
          .end = a.kv.contains("end") ? parse_utc(a.kv.at("end")) : m.end,
          .category = a.get("category", "target"), .currency = a.get("currency", "USD"),
          .memory_budget_bytes = 0, .intervals = parse_int<int>(a.get("intervals", "8")),
          .attempt_timeout_ms = parse_int<int>(a.get("timeout-ms", "60000")),
          .max_attempts = parse_int<int>(a.get("attempts", "3"))};
  const auto mib = parse_int<int64_t>(a.get("memory-mib", "512"));
  if (mib < 1 || mib > (int64_t{1} << 20)) throw InvalidInput("--memory-mib out of range");
  q.memory_budget_bytes = mib << 20;
  q.validate();
  Coordinator c(m, a.need("pg"), a.need("db"));
  const std::string plan = a.get("plan", "C"), delay = a.get("delay", "none");
  const auto sim = sim_profile(delay);
  const bool csv = a.kv.contains("csv");

  std::optional<Planner> planner;
  if (a.kv.contains("model"))
    planner.emplace(CostModel::load(a.kv.at("model")), a.need("family"), delay, c.eligible_count(q.category), q.memory_budget_bytes);
  Policy policy;
  if (plan == "static" || plan == "adaptive") {
    if (!planner) throw InvalidInput("--plan " + plan + " needs --model and --family");
    policy = planned_policy(*planner, q.intervals, plan == "adaptive", csv ? nullptr : print_decision);
  } else if (plan.size() == 1 && plan[0] >= 'A' && plan[0] <= 'C') {
    const auto p = static_cast<Plan>(plan[0] - 'A');
    if (planner) planner->require_feasible({p, p});
    policy = fixed_policy({p, p});
  } else {
    throw InvalidInput(kUsage);
  }
  const auto r = c.run(q, policy, {.sim = [sim](int, int, int) { return sim; }, .stop = stop});
  if (csv) {
    for (const auto& x : r.ranking)
      std::cout << x.venue << ',' << to_string(x.totals.value) << ',' << to_string(x.totals.fee) << ',' << x.totals.rows << '\n';
    return 0;
  }
  if (a.kv.contains("naive")) print_naive(m, q);
  std::cout << "Venue ranking, cheapest exact fee rate first:\n";
  for (const auto& x : r.ranking)
    std::cout << std::format("  {:<8} {} bps  = 10000 x {} / {} cents, {} trades\n", x.venue, display_bps(x.totals),
                             to_string(x.totals.fee), to_string(x.totals.value), x.totals.rows);
  if (r.ranking.empty()) std::cout << "  (no eligible volume)\n";
  int64_t rows = 0, req = 0, resp = 0;
  for (const auto& t : r.trace) rows += t.returned, req += t.fetch.request_bytes, resp += t.fetch.response_bytes;
  std::string path;
  for (const auto& combo : r.combos) path += (path.empty() ? "" : " ") + combo_name(combo);
  std::cout << std::format("plan {} | {} rows returned | {} bytes sent, {} received | tracked peak {} bytes\n"
                           "{:.2f} ms total, {:.2f} planning, {} switches costing {:.2f} ms | delay profile '{}' is simulated\n"
                           "plans by interval: {}\n",
                           plan, rows, req, resp, r.tracked_peak_bytes, r.total_ms, r.planning_ms, r.switches, r.transition_ms,
                           delay, path);
  return 0;
}

}  // namespace

int main(int argc, char** argv) try {
  // On SIGINT or SIGTERM, cancel both source queries and skip the ranking.
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &signals, nullptr);
  std::stop_source stop;
  const std::jthread watcher([&](std::stop_token done) {
    const timespec slice{0, 50'000'000};
    while (!done.stop_requested())
      if (sigtimedwait(&signals, nullptr, &slice) > 0) stop.request_stop();
  });
  return run(argc, argv, stop.get_token());
} catch (const ResourceLimit& e) {
  std::cerr << "resource limit: " << e.what() << "\n";
  return 3;
} catch (const Cancelled& e) {
  std::cerr << "cancelled: " << e.what() << "\n";
  return 4;
} catch (const std::exception& e) {
  std::cerr << "error: " << e.what() << "\n";
  return 1;
}
