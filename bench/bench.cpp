// Generate and load the data and compute the reference answers before starting the benchmark.
//   fedsql_bench calibrate PG DATA OUT              fit and freeze OUT/model
//   fedsql_bench run PG DATA OUT REPS WARMUPS       log every static decision, then time the policies
//   fedsql_bench report OUT                         rebuild OUT/report.md from OUT/runs.csv alone
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <filesystem>
#include <format>
#include <iostream>
#include <thread>
#include "executor/coordinator.hpp"

using namespace fedsql;
namespace {

constexpr int kIntervals = 8;
constexpr int64_t kBudget = int64_t{512} << 20;
const std::vector<std::string> kPolicies{"A", "B", "C", "static", "adaptive"};

using Table = std::vector<std::vector<std::string>>;
Table read_table(const std::string& path) {  // our CSV files have no quoted fields
  Table t;
  for (const auto& line : split(read_file(path), '\n'))
    if (!line.empty()) t.push_back(split(line, ','));
  if (t.empty()) throw InvalidInput("empty table " + path);
  const size_t width = t[0].size();
  for (const auto& r : t)
    if (r.size() != width) throw InvalidInput("ragged row in " + path);
  t.erase(t.begin());
  return t;
}
std::string root_file(const std::string& name) {
  const char* root = std::getenv("FEDSQL_ROOT");
  return std::string(root ? root : ".") + "/fixtures/" + name;
}
double median(std::vector<double> v) {
  if (v.empty()) throw Error("median of nothing");
  std::ranges::sort(v);
  const size_t n = v.size();
  return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}
Query query_for(const Manifest& m, int intervals) {
  return {.start = m.start, .end = m.end, .category = "target", .currency = m.currency, .memory_budget_bytes = kBudget, .intervals = intervals};
}
RunOptions with_delay(const std::string& profile) {
  const auto d = sim_profile(profile);
  return {.sim = [d](int, int, int) { return d; }, .stop = {}};
}
Combo both(Plan p) { return {p, p}; }

// ---------------------------------------------------------------- calibration

struct Samples { std::vector<std::vector<double>> x; std::vector<double> y; };
void add(Samples& s, std::vector<double> x, double y) {
  s.x.push_back(std::move(x));
  s.y.push_back(std::max(y, 1e-6));
}

void calibrate(const std::string& pg, const std::string& data, const std::string& out) {
  CostModel m;
  std::array<Samples, 3> source, local, response;
  Samples request, memory;
  std::map<std::string, Samples> link;
  std::vector<double> switching;
  for (const auto& d : read_table(root_file("datasets.csv"))) {
    if (d[1] != "calibration") continue;
    Coordinator c(load_manifest(data + "/" + d[0]), pg, d[0]);
    for (const int intervals : {4, kIntervals, 2 * kIntervals}) {
      const auto q = query_for(c.manifest(), intervals);
      std::vector<double> scanned;  // rows scanned per partition, measured with plan A
      for (const Plan p : {Plan::A, Plan::B, Plan::C}) {
        const auto pi = static_cast<size_t>(p);
        std::vector<QueryResult> runs;
        for (int rep = 0; rep < 4; ++rep) runs.push_back(c.run(q, fixed_policy(both(p)), with_delay("low")));
        runs.erase(runs.begin());  // warmup
        const auto& first = runs[0];
        const auto ids = p == Plan::A ? 0.0 : static_cast<double>(first.eligible_ids);
        double staged_peak = 0, returned = 0, matched = 0;
        for (size_t i = 0; i < first.trace.size(); ++i) {
          const auto& t = first.trace[i];
          const auto mid = [&](auto f) {
            std::vector<double> v;
            for (const auto& r : runs) v.push_back(f(r.trace[i]));
            return median(v);
          };
          if (p == Plan::A) scanned.push_back(static_cast<double>(t.returned));
          const auto rows = static_cast<double>(t.returned), hit = static_cast<double>(t.matched);
          add(source[pi], {1, scanned.at(i), p == Plan::A ? 0 : hit, ids}, mid([](const auto& x) { return x.fetch.source_ms; }));
          add(local[pi], {1, rows}, mid([](const auto& x) { return x.local_ms; }));
          add(response[pi], {1, rows}, static_cast<double>(t.fetch.response_bytes));
          if (p != Plan::A) add(request, {1, ids}, static_cast<double>(t.fetch.request_bytes));
          add(link["low"], {1, static_cast<double>(t.fetch.request_bytes + t.fetch.response_bytes)},
              mid([](const auto& x) { return x.fetch.link_ms; }));
          returned += rows;
          matched += hit;
          if (i % 2 == 1) staged_peak = std::max(staged_peak, rows + static_cast<double>(first.trace[i - 1].returned));
        }
        add(memory, {1, p == Plan::C ? 0 : staged_peak, ids}, static_cast<double>(first.tracked_peak_bytes));
        const auto n = static_cast<double>(first.trace.size());
        if (intervals == kIntervals && p == Plan::A) m.stats[d[0]] = {returned / n, returned > 0 ? matched / returned : 0, 0};
        if (intervals == kIntervals && p == Plan::C) m.stats[d[0]].groups = returned / n;
      }
    }
    const auto q = query_for(c.manifest(), kIntervals);
    for (const Plan p : {Plan::A, Plan::B, Plan::C})
      for (const auto& t : c.run(q, fixed_policy(both(p)), with_delay("high")).trace)
        add(link["high"], {1, static_cast<double>(t.fetch.request_bytes + t.fetch.response_bytes)}, t.fetch.link_ms);
    std::vector<double> cost;  // force a switch mid-query to measure its cost
    for (int rep = 0; rep < 5; ++rep)
      cost.push_back(c.run(q, [](int i, const IntervalObservation*) { return both(i < kIntervals / 2 ? Plan::A : Plan::C); },
                           with_delay("low")).transition_ms);
    switching.push_back(median(cost));
    std::cout << std::format("calibrated on {}: switch {:.2f} ms\n", d[0], switching.back());
  }
  for (size_t p = 0; p < 3; ++p)
    m.plan[p] = {fit_nonnegative(source[p].x, source[p].y), fit_nonnegative(local[p].x, local[p].y),
                 fit_nonnegative(response[p].x, response[p].y)};
  m.request = fit_nonnegative(request.x, request.y);
  m.memory = fit_nonnegative(memory.x, memory.y);
  for (const auto& [k, s] : link) m.link[k] = fit_nonnegative(s.x, s.y);
  m.switch_ms = std::ranges::max(switching);  // budget for the slowest calibration dataset
  const std::string path = out + "/model";
  m.save(path);
  if (chmod(path.c_str(), 0444) != 0) throw Error("cannot freeze " + path);
}

// ---------------------------------------------------------------- measurement

struct Log {
  std::ofstream f;
  std::string path;
  Log(const std::string& p, const std::string& header) : f(p, std::ios::binary), path(p) { line(header); }
  void line(const std::string& s) {
    f << s << '\n';
    if (!f.flush()) throw Error("cannot write " + path);
  }
  void sync() const {
    const int fd = open(path.c_str(), O_RDONLY);
    const bool ok = fd >= 0 && fsync(fd) == 0;
    if (fd >= 0) close(fd);
    if (!ok) throw Error("cannot fsync " + path);
  }
};

int64_t wall_us() {
  using namespace std::chrono;
  return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
}
void reset_peak_rss() { std::ofstream("/proc/self/clear_refs") << "5"; }
int64_t peak_rss_kib() {
  for (const auto& line : split(read_file("/proc/self/status"), '\n'))
    if (line.starts_with("VmHWM:")) return std::stoll(line.substr(6));
  throw Error("no VmHWM");
}

void write_machine(const std::string& out) {
  std::ofstream f(out + "/machine.txt");
  utsname u{};
  uname(&u);
  std::string cpu = "unknown";
  for (const auto& line : split(read_file("/proc/cpuinfo"), '\n'))
    if (line.starts_with("model name")) { cpu = line.substr(line.find(':') + 2); break; }
  f << "cpu=" << cpu << "\nhardware_threads=" << std::thread::hardware_concurrency()
    << "\nmemory_mib=" << sysconf(_SC_PHYS_PAGES) / 256 << "\nkernel=" << u.release << "\ncompiler=g++ " << __VERSION__
    << "\nduckdb=" << duckdb_library_version() << "\nlibpq=" << PQlibVersion() << "\nloadavg_at_start=" << read_file("/proc/loadavg")
    << "cache_state=warm: warmups discarded; OS and PostgreSQL caches never dropped\n"
       "network=Unix sockets on one machine; link delay is SIMULATED (low 0.5 ms + 5 ms/MiB; high 20 ms + 100 ms/MiB)\n";
}

void measure(const std::string& pg, const std::string& data, const std::string& out, int reps, int warmups) {
  const std::string model_path = out + "/model", model_sha = sha256_file(model_path);
  const auto model = CostModel::load(model_path);
  const auto workloads = read_table(root_file("workloads.csv"));
  write_machine(out);
  Log decisions(out + "/decisions.csv", "seq,wall_us,workload,policy,rep,interval,from,combo,predicted_ms,bytes,peak_bytes,"
                                        "switch_cost_ms,margin_ms,feasible,chosen,model_sha256,reason");
  Log runs(out + "/runs.csv", "seq,wall_us,workload,policy,rep,warmup,total_ms,planning_ms,transition_ms,link_ms,switches,plans,"
                              "request_bytes,response_bytes,tracked_peak_bytes,rss_peak_kib,returned_rows,attempts,matches_reference");
  Log intervals(out + "/intervals.csv", "run_seq,interval,source,plan,scanned,returned,matched,request_bytes,response_bytes,"
                                        "source_ms,link_ms,local_ms,attempts");
  int64_t seq = 0;
  const auto log_decision = [&](const std::string& w, const std::string& policy, int rep, const Decision& d) {
    for (const auto& a : d.alternatives)
      decisions.line(std::format("{},{},{},{},{},{},{},{},{:.4f},{},{},{:.4f},{:.4f},{},{},{},{}", ++seq, wall_us(), w, policy, rep,
                                 d.interval, d.from ? combo_name(*d.from) : "-", combo_name(a.combo), a.remaining_ms, a.bytes,
                                 a.peak_bytes, d.switch_cost_ms, d.margin_ms, int{a.feasible}, int{a.combo == d.chosen}, model_sha, d.reason));
  };
  struct Prepared { std::string name, delay, expected; std::unique_ptr<Coordinator> c; std::optional<Planner> planner; Combo choice; };
  std::vector<Prepared> all;
  // Save all static choices before timing any held-out workload. No peeking at the answer key.
  for (const auto& w : workloads) {
    const std::string dir = data + "/" + w[1];
    Prepared p{.name = w[0], .delay = w[3], .expected = read_file(dir + "/reference.csv"),
               .c = std::make_unique<Coordinator>(load_manifest(dir), pg, w[1]), .planner = {}, .choice = {}};
    p.planner.emplace(model, w[2], w[3], p.c->eligible_count("target"), kBudget);
    const auto d = Planner(*p.planner).initial(kIntervals);
    log_decision(p.name, "static", -1, d);
    p.choice = d.chosen;
    all.push_back(std::move(p));
  }
  decisions.sync();

  int mismatches = 0;
  for (auto& w : all) {
    const auto q = query_for(w.c->manifest(), kIntervals);
    for (int rep = -warmups; rep < reps; ++rep) {
      for (size_t k = 0; k < kPolicies.size(); ++k) {  // rotated order
        const auto& name = kPolicies[(k + static_cast<size_t>(rep + warmups)) % kPolicies.size()];
        std::vector<Decision> made;
        const auto keep = [&](const Decision& d) { made.push_back(d); };
        const Policy policy = name.size() == 1 ? fixed_policy(both(static_cast<Plan>(name[0] - 'A')))
                                               : planned_policy(*w.planner, kIntervals, name == "adaptive", keep);
        reset_peak_rss();
        const auto r = w.c->run(q, policy, with_delay(w.delay));
        const auto rss = peak_rss_kib();
        std::string answer, plans;
        for (const auto& x : r.ranking)
          answer += std::format("{},{},{},{}\n", x.venue, to_string(x.totals.value), to_string(x.totals.fee), x.totals.rows);
        for (const auto& c : r.combos) plans += (plans.empty() ? "" : "|") + combo_name(c);
        const bool ok = answer == w.expected;
        mismatches += !ok;
        if (name == "static" && r.combos[0] != w.choice) throw Error("static plan differs from the logged decision");
        if (name == "adaptive") for (const auto& d : made) log_decision(w.name, name, rep, d);
        int64_t req = 0, resp = 0, rows = 0, attempts = 0;
        double link = 0;
        for (size_t i = 0; i < r.trace.size(); i += kSources) link += std::max(r.trace[i].fetch.link_ms, r.trace[i + 1].fetch.link_ms);
        const int64_t run_seq = ++seq;
        for (const auto& t : r.trace) {
          req += t.fetch.request_bytes, resp += t.fetch.response_bytes, rows += t.returned, attempts += t.attempts;
          intervals.line(std::format("{},{},{},{},{},{},{},{},{},{:.4f},{:.4f},{:.4f},{}", run_seq, t.interval, t.source, plan_char(t.plan),
                                     t.scanned ? std::to_string(*t.scanned) : "", t.returned, t.matched, t.fetch.request_bytes,
                                     t.fetch.response_bytes, t.fetch.source_ms, t.fetch.link_ms, t.local_ms, t.attempts));
        }
        runs.line(std::format("{},{},{},{},{},{},{:.4f},{:.4f},{:.4f},{:.4f},{},{},{},{},{},{},{},{},{}", run_seq, wall_us(), w.name, name, rep,
                              int{rep < 0}, r.total_ms, r.planning_ms, r.transition_ms, link, r.switches, plans, req, resp,
                              r.tracked_peak_bytes, rss, rows, attempts, int{ok}));
      }
    }
    std::cout << "measured " << w.name << std::endl;
  }
  if (sha256_file(model_path) != model_sha) throw Error("cost model changed during the held-out run");
  if (mismatches) throw Error(std::format("{} runs differ from the reference", mismatches));
}

// ---------------------------------------------------------------- report

void report(const std::string& out) {
  const DuckDb db;
  const DuckConn c(db);
  const std::vector<std::string> p{out + "/runs.csv"};
  c.exec("CREATE TABLE runs AS SELECT * FROM read_csv($1, header=true)", p);
  struct Cell { double median, p95, link, overhead, switches, rss, tracked; std::string plans, bytes; int64_t n; };
  std::map<std::string, std::map<std::string, Cell>> cells;
  std::vector<std::string> order;
  for (const auto& r : c.rows(
           "SELECT workload, policy, median(total_ms)::DOUBLE::VARCHAR, quantile_cont(total_ms, 0.95)::DOUBLE::VARCHAR, "
           "median(link_ms)::DOUBLE::VARCHAR, median(planning_ms + transition_ms)::DOUBLE::VARCHAR, median(switches)::DOUBLE::VARCHAR, "
           "(max(rss_peak_kib) / 1024)::DOUBLE::VARCHAR, (max(tracked_peak_bytes) / 1048576)::DOUBLE::VARCHAR, "
           "mode(plans)::VARCHAR, median(request_bytes + response_bytes)::BIGINT::VARCHAR, count(*)::VARCHAR "
           "FROM runs WHERE warmup = 0 GROUP BY workload, policy ORDER BY min(seq)")) {
    if (std::ranges::find(order, r[0]) == order.end()) order.push_back(r[0]);
    cells[r[0]][r[1]] = {std::stod(r[2]), std::stod(r[3]), std::stod(r[4]), std::stod(r[5]), std::stod(r[6]),
                         std::stod(r[7]), std::stod(r[8]), r[9], r[10], std::stoll(r[11])};
  }
  const auto differing = c.rows("SELECT count(*)::VARCHAR FROM runs WHERE matches_reference <> 1").at(0).at(0);
  const auto total = c.rows("SELECT count(*)::VARCHAR FROM runs").at(0).at(0);

  std::string main, tail, loss;
  double worst = -1;
  std::string worst_at;
  for (const auto& w : order) {
    const auto& by = cells.at(w);
    for (const auto& policy : kPolicies)
      if (!by.contains(policy)) throw InvalidInput("runs.csv has no measured " + policy + " runs for " + w);
    std::string fastest = "A";
    for (const char* f : {"B", "C"}) if (by.at(f).median < by.at(fastest).median) fastest = f;
    const double best = by.at(fastest).median;
    const auto &st = by.at("static"), &ad = by.at("adaptive");
    const std::string pick = st.plans.substr(0, 2);
    // If both sources chose the same plan, use its fixed runs to isolate the cost of the choice.
    const double error = (pick[0] == pick[1] ? by.at(pick.substr(0, 1)).median : st.median) / best - 1;
    if (error > worst) worst = error, worst_at = w;
    main += std::format("| {} | {:.1f} | {:.1f} | {:.1f} | {} | {} | {:.1f} | {:.1f} | {:.3f} | {:.3f} | {:.1f}% | {:g} | {} |\n", w, by.at("A").median,
                        by.at("B").median, by.at("C").median, fastest, pick, st.median, ad.median, st.median / best, ad.median / best,
                        100 * error, ad.switches, [&] { std::string s = ad.plans; std::ranges::replace(s, '|', ' '); return s; }());
    for (const auto& policy : kPolicies) {
      const auto& x = by.at(policy);
      tail += std::format("| {} | {} | {} | {:.1f} | {:.1f} | {:.1f} | {:.2f} | {} | {:.1f} | {:.0f} |\n", w, policy, x.n, x.median, x.p95, x.link,
                          x.overhead, x.bytes, x.tracked, x.rss);
      if (policy.size() == 1 || x.median <= 1.02 * best) continue;
      const auto& f = by.at(fastest);
      const double d_total = x.median - best, d_link = x.link - f.link, d_over = x.overhead - f.overhead, d_exec = d_total - d_link - d_over;
      const std::string same = fastest + fastest;
      bool other = false;
      for (const auto& combo : split(x.plans, '|')) other |= combo != same;
      loss += std::format("| {} | {} | +{:.1f} | {:+.1f} | {:+.1f} | {:+.1f} | {} |\n", w, policy, d_total, d_link, d_exec, d_over,
                          !other ? "same plan as the fastest: run-to-run variation and overhead"
                                 : std::string("estimation (chose another plan), paid mostly in ") + (d_link > d_exec ? "movement" : "execution"));
    }
  }
  std::ofstream f(out + "/report.md", std::ios::binary);
  f << "# Held-out comparison\n\nSynthetic data, local PostgreSQL, SIMULATED link delay. Generated from `runs.csv` only.\n\n"
    << "Runs checked against the independent reference: " << total << ". Differences: " << differing << ".\n"
    << std::format("Worst selection error of the frozen planner: {:.1f}% ({}).\n\n", 100 * worst, worst_at)
    << "Median milliseconds. Ratios are policy median / fastest fixed median; below 1 beats every fixed plan.\n\n"
    << "| workload | A | B | C | fastest fixed | static choice | static | adaptive | static ratio | adaptive ratio | selection error | switches | adaptive plans |\n"
    << "|---|---:|---:|---:|---|---|---:|---:|---:|---:|---:|---:|---|\n" << main
    << "\n## Losses above 2%\n\nDifference from the fastest fixed plan, split by median component (ms).\n\n"
    << (loss.empty() ? "None.\n" : "| workload | policy | total | movement | execution | planning + switching | cause |\n|---|---|---:|---:|---:|---:|---|\n" + loss)
    << "\n## Detail\n\np95 comes from few samples and is provisional.\n\n"
    << "| workload | policy | n | median ms | p95 ms | link ms (simulated) | planning + switching ms | socket bytes | tracked peak MiB | process peak MiB |\n"
    << "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|\n" << tail;
  if (!f.flush()) throw Error("cannot write report");
  if (differing != "0") throw Error(differing + " unexplained result differences");
}

}  // namespace

int main(int argc, char** argv) try {
  const std::string cmd = argc > 1 ? argv[1] : "";
  if (cmd == "calibrate" && argc == 5) calibrate(argv[2], argv[3], argv[4]);
  else if (cmd == "run" && argc == 7) {
    const int reps = parse_int<int>(argv[5]), warmups = parse_int<int>(argv[6]);
    if (reps < 1 || warmups < 0) throw InvalidInput("bad repeat counts");
    measure(argv[2], argv[3], argv[4], reps, warmups);
  } else if (cmd == "report" && argc == 3) report(argv[2]);
  else throw InvalidInput("usage: fedsql_bench calibrate PG DATA OUT | run PG DATA OUT REPS WARMUPS | report OUT");
} catch (const std::exception& e) {
  std::cerr << "fedsql_bench: " << e.what() << "\n";
  return 1;
}
