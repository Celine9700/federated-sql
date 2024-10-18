#include "planner/planner.hpp"
#include <cmath>
#include <format>
#include <fstream>
#include "core/kv.hpp"

namespace fedsql {
namespace {

double dot(const std::vector<double>& c, std::initializer_list<double> x) {
  if (c.size() != x.size()) throw InvalidInput("cost model has the wrong shape");
  double s = 0;
  auto it = x.begin();
  for (double v : c) s += v * *it++;
  return s;
}
std::string join(const std::vector<double>& v) {
  std::string s;
  for (double x : v) s += std::format("{}{}", s.empty() ? "" : ",", x);  // shortest round-trip form
  return s;
}
std::vector<double> numbers(const std::string& s) {
  std::vector<double> v;
  for (const auto& f : split(s, ',')) {
    double d = 0;
    auto [p, ec] = std::from_chars(f.data(), f.data() + f.size(), d);
    if (ec != std::errc{} || p != f.data() + f.size() || !std::isfinite(d) || d < 0)
      throw InvalidInput("cost model value must be a nonnegative number: " + f);
    v.push_back(d);
  }
  return v;
}

}  // namespace

void CostModel::save(const std::string& path) const {
  std::ofstream out(path, std::ios::binary);
  out << "# Frozen cost model, fitted on the calibration datasets only. Times in ms.\n";
  for (int p = 0; p < 3; ++p) {
    const auto& m = plan[static_cast<size_t>(p)];
    const char n = static_cast<char>('A' + p);
    out << n << ".source=" << join(m.source) << "\n" << n << ".local=" << join(m.local) << "\n"
        << n << ".response=" << join(m.response) << "\n";
  }
  out << "request=" << join(request) << "\nmemory=" << join(memory) << "\nswitch_ms=" << std::format("{}", switch_ms) << "\n";
  for (const auto& [k, v] : link) out << "link." << k << "=" << join(v) << "\n";
  for (const auto& [k, s] : stats) out << "stats." << k << "=" << join({s.scanned, s.selectivity, s.groups}) << "\n";
  if (!out.flush()) throw Error("cannot write " + path);
}

CostModel CostModel::load(const std::string& path) {
  const auto kv = KeyValues::load(path);
  CostModel m;
  for (int p = 0; p < 3; ++p) {
    const std::string n(1, static_cast<char>('A' + p));
    m.plan[static_cast<size_t>(p)] = {numbers(kv.at(n + ".source")), numbers(kv.at(n + ".local")), numbers(kv.at(n + ".response"))};
  }
  m.request = numbers(kv.at("request"));
  m.memory = numbers(kv.at("memory"));
  m.switch_ms = numbers(kv.at("switch_ms")).at(0);
  for (const auto& [k, v] : kv.kv) {
    if (k.starts_with("link.")) m.link[k.substr(5)] = numbers(v);
    if (k.starts_with("stats.")) {
      const auto s = numbers(v);
      if (s.size() != 3) throw InvalidInput("bad stats for " + k);
      m.stats[k.substr(6)] = {s[0], s[1], s[2]};
    }
  }
  return m;
}

std::vector<double> fit_nonnegative(const std::vector<std::vector<double>>& x, const std::vector<double>& y) {
  if (x.empty() || x.size() != y.size()) throw InvalidInput("cannot fit an empty calibration set");
  const size_t k = x[0].size();
  std::vector<std::vector<double>> gram(k, std::vector<double>(k));
  std::vector<double> rhs(k), norm(k), c(k);
  for (size_t r = 0; r < x.size(); ++r) {
    if (!(y[r] > 0)) throw InvalidInput("calibration target must be positive");
    for (size_t i = 0; i < k; ++i) norm[i] += (x[r][i] / y[r]) * (x[r][i] / y[r]);
  }
  for (double& n : norm) n = n > 0 ? std::sqrt(n) : 1;
  for (size_t r = 0; r < x.size(); ++r)
    for (size_t i = 0; i < k; ++i) {
      rhs[i] += x[r][i] / y[r] / norm[i];
      for (size_t j = 0; j < k; ++j) gram[i][j] += x[r][i] / y[r] / norm[i] * (x[r][j] / y[r] / norm[j]);
    }
  for (int sweep = 0; sweep < 20'000; ++sweep) {
    double moved = 0;
    for (size_t i = 0; i < k; ++i) {
      if (gram[i][i] == 0) continue;
      double g = rhs[i];
      for (size_t j = 0; j < k; ++j) g -= gram[i][j] * c[j];
      const double next = std::max(0.0, c[i] + g / gram[i][i]);
      moved = std::max(moved, std::abs(next - c[i]));
      c[i] = next;
    }
    if (moved < 1e-12) break;
  }
  for (size_t i = 0; i < k; ++i) c[i] /= norm[i];
  return c;
}

Planner::Planner(const CostModel& m, const std::string& family, const std::string& profile, int64_t eligible_ids,
                 int64_t budget_bytes)
    : model_(m), ids_(static_cast<double>(eligible_ids)), budget_(budget_bytes) {
  const auto s = m.stats.find(family);
  const auto l = m.link.find(profile);
  if (s == m.stats.end()) throw InvalidInput("no calibration statistics for " + family);
  if (l == m.link.end()) throw InvalidInput("no calibrated link for profile " + profile);
  est_.fill(s->second);
  link_ = l->second;
}

namespace {
double returned_rows(Plan p, double scanned, double matched, double groups) {
  return p == Plan::A ? scanned : p == Plan::B ? matched : std::min(groups, matched);
}
}  // namespace

double Planner::path_ms(int source, Plan p, double scanned, double matched) const {
  const auto& c = model_.plan[static_cast<size_t>(p)];
  const double ids = p == Plan::A ? 0 : ids_;
  const double request = p == Plan::A ? model_.request.at(0) : dot(model_.request, {1, ids});
  const double response = dot(c.response, {1, returned_rows(p, scanned, matched, est_[static_cast<size_t>(source)].groups)});
  return dot(c.source, {1, scanned, matched, ids}) + dot(link_, {1, request + response});
}

Alternative Planner::predict(const Combo& combo, int remaining) const {
  double path = 0, local = 0, bytes = 0, staged = 0;
  bool pushed = false;
  for (int s = 0; s < kSources; ++s) {
    const auto i = static_cast<size_t>(s);
    const Plan p = combo[i];
    const auto& e = est_[i];
    const auto& c = model_.plan[static_cast<size_t>(p)];
    const double matched = e.scanned * e.selectivity, rows = returned_rows(p, e.scanned, matched, e.groups);
    path = std::max(path, scale_[i] * path_ms(s, p, e.scanned, matched));  // sources run in parallel
    local += dot(c.local, {1, rows});                                      // local work runs one source at a time
    bytes += dot(c.response, {1, rows}) + (p == Plan::A ? model_.request.at(0) : dot(model_.request, {1, ids_}));
    if (p != Plan::C) staged += rows;
    pushed |= p != Plan::A;
  }
  Alternative a;
  a.combo = combo;
  a.remaining_ms = (path + local) * remaining;
  a.bytes = static_cast<int64_t>(bytes * remaining);
  a.peak_bytes = kEngineReserveBytes + static_cast<int64_t>(dot(model_.memory, {1, staged, pushed ? ids_ : 0}));
  a.feasible = a.peak_bytes <= budget_;
  return a;
}

std::vector<Alternative> Planner::all(int remaining) const {
  std::vector<Alternative> v;
  for (const Plan a : {Plan::A, Plan::B, Plan::C})
    for (const Plan b : {Plan::A, Plan::B, Plan::C}) v.push_back(predict({a, b}, remaining));
  return v;
}

const Alternative& Planner::cheapest(const std::vector<Alternative>& alts) const {
  const Alternative* best = nullptr;
  int64_t smallest = INT64_MAX;
  for (const auto& a : alts) {
    smallest = std::min(smallest, a.peak_bytes);
    if (a.feasible && (!best || a.remaining_ms < best->remaining_ms)) best = &a;
  }
  if (!best)
    throw ResourceLimit(std::format("no plan fits: smallest expected peak {} bytes, budget {} bytes", smallest, budget_));
  return *best;
}

void Planner::require_feasible(const Combo& c) const {
  const auto a = predict(c, 1);
  if (!a.feasible)
    throw ResourceLimit(std::format("plan {} rejected: expected peak {} bytes exceeds budget {} bytes", combo_name(c),
                                    a.peak_bytes, budget_));
}

Decision Planner::initial(int intervals) {
  Decision d;
  d.alternatives = all(intervals);
  const auto& best = cheapest(d.alternatives);
  d.chosen = best.combo;
  const auto rejected = std::ranges::count_if(d.alternatives, [](const auto& a) { return !a.feasible; });
  d.reason = std::format("cheapest feasible; {} of 9 combinations over the memory budget", rejected);
  return d;
}

Decision Planner::at_boundary(int next_interval, int intervals, const Combo& current, const IntervalObservation& seen) {
  for (int s = 0; s < kSources; ++s) {
    const auto i = static_cast<size_t>(s);
    const auto& o = seen[i];
    auto& e = est_[i];
    const auto matched = static_cast<double>(o.matched);
    if (o.scanned) {
      e.scanned = static_cast<double>(*o.scanned);
      if (*o.scanned > 0) e.selectivity = matched / e.scanned;
    } else if (e.selectivity > 0) {
      // B and C hide how many trades they filtered out. Reuse the last known selectivity.
      // If selectivity changed, this looks like a change in trade density. See README for details.
      e.scanned = matched / e.selectivity;
    }
    if (o.plan == Plan::C && o.returned > 0) e.groups = static_cast<double>(o.returned);
    const double expected = path_ms(s, o.plan, o.scanned ? static_cast<double>(*o.scanned) : e.scanned, matched);
    if (expected > 0) scale_[i] = std::clamp(o.path_ms / expected, 0.25, 4.0);
  }
  Decision d;
  d.interval = next_interval;
  d.from = current;
  d.switch_cost_ms = model_.switch_ms;
  d.alternatives = all(intervals - next_interval);
  const auto& best = cheapest(d.alternatives);
  const auto& stay = *std::ranges::find(d.alternatives, current, &Alternative::combo);
  d.margin_ms = std::max(kMarginMs, kMarginFraction * stay.remaining_ms);
  const double saving = stay.remaining_ms - best.remaining_ms;
  d.chosen = current;
  if (!stay.feasible) {
    d.chosen = best.combo;
    d.reason = std::format("current plan expected to need {} bytes and no longer fits", stay.peak_bytes);
  } else if (best.combo == current) {
    d.reason = "current plan is still the cheapest";
  } else if (saving > d.switch_cost_ms + d.margin_ms) {
    d.chosen = best.combo;
    d.reason = std::format("switch: predicted saving {:.2f} ms > cost {:.2f} + margin {:.2f}", saving, d.switch_cost_ms, d.margin_ms);
  } else {
    d.reason = std::format("stay: predicted saving {:.2f} ms <= cost {:.2f} + margin {:.2f}", saving, d.switch_cost_ms, d.margin_ms);
  }
  return d;
}

}  // namespace fedsql
