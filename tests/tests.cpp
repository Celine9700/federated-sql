// CTest runs each TEST separately. Each name includes its task ID.
// The fixture starts two PostgreSQL clusters. Each test loads its own databases.
#include <sys/wait.h>
#include <unistd.h>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <iostream>
#include <thread>
#include "executor/coordinator.hpp"

using namespace fedsql;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::format("line {}: CHECK({})", __LINE__, #x)); } while (0)
#define THROWS(type, text, expr) do { bool hit = false; \
    try { (void)(expr); } catch (const type& e) { hit = std::string(e.what()).contains(text); \
      if (!hit) throw std::runtime_error(std::format("line {}: wrong message: {}", __LINE__, e.what())); } \
    if (!hit) throw std::runtime_error(std::format("line {}: no {} from {}", __LINE__, #type, #expr)); } while (0)

std::map<std::string, void (*)()>& tests() { static std::map<std::string, void (*)()> t; return t; }
#define TEST(name) void name(); const bool name##_registered = tests().emplace(#name, name).second; void name()

namespace {

std::string env(const char* k) {
  const char* v = std::getenv(k);
  if (!v) throw std::runtime_error(std::string("run through ctest: missing ") + k);
  return v;
}
const std::string kWindow = " 2026-11-01T00:00:00Z 2026-12-01T00:00:00Z target";
constexpr const char* kHeader = "source_id,trade_id,venue,traded_at,instrument_id,value_cents,fee_cents\n";
constexpr int64_t kMiB = 1 << 20;

int shell(const std::string& cmd) {
  const int r = std::system(cmd.c_str());
  return WIFEXITED(r) ? WEXITSTATUS(r) : 128;
}
void must(const std::string& cmd) { if (shell(cmd) != 0) throw std::runtime_error("command failed: " + cmd); }
void write(const std::string& path, const std::string& text) {
  fs::create_directories(fs::path(path).parent_path());
  std::ofstream f(path, std::ios::binary);
  f << text;
  CHECK(f.flush());
}
std::string work(const std::string& name) { return env("FEDSQL_BIN") + "/test-data/" + name; }

struct Trades { std::string s0, s1, catalog = "AAA,target\nBBB,other\n"; };
std::string dataset(const std::string& name, const Trades& t) {  // writes, seals and loads a small dataset
  const auto d = work(name);
  write(d + "/source0.csv", kHeader + t.s0);
  write(d + "/source1.csv", kHeader + t.s1);
  write(d + "/catalog.csv", "instrument_id,category\n" + t.catalog);
  must(env("FEDSQL_BIN") + "/generate --seal " + d + " " + name);
  must(env("FEDSQL_ROOT") + "/infra/pg.sh load " + env("FEDSQL_PG") + " " + d + " " + name);
  return d;
}
std::string generated(const std::string& name, const std::string& args_before_seed, int seed, int instruments = 2000) {
  const auto d = work(name);
  must(std::format("{}/generate {} {} {} {} {}", env("FEDSQL_BIN"), name, args_before_seed, seed, instruments, d));
  must(env("FEDSQL_ROOT") + "/infra/pg.sh load " + env("FEDSQL_PG") + " " + d + " " + name);
  return d;
}
std::string load_starter(const std::string& db) {
  const auto d = env("FEDSQL_ROOT") + "/fixtures/starter";
  must(env("FEDSQL_ROOT") + "/infra/pg.sh load " + env("FEDSQL_PG") + " " + d + " " + db);
  return d;
}
std::string reference(const std::string& dir) {
  const auto out = work(fs::path(dir).filename().string() + "-ref-" + std::to_string(getpid()));
  fs::create_directories(fs::path(out).parent_path());
  must(env("FEDSQL_BIN") + "/reference " + dir + kWindow + " > " + out);
  return read_file(out);
}
std::string text(const std::vector<Ranked>& r) {
  std::string s;
  for (const auto& x : r) s += std::format("{},{},{},{}\n", x.venue, to_string(x.totals.value), to_string(x.totals.fee), x.totals.rows);
  return s;
}
Query query(int intervals = 1, const std::string& category = "target") {
  return {.start = parse_utc("2026-11-01T00:00:00Z"), .end = parse_utc("2026-12-01T00:00:00Z"), .category = category,
          .currency = "USD", .memory_budget_bytes = 256 * kMiB, .intervals = intervals};
}
int64_t returned(const QueryResult& r) {
  int64_t n = 0;
  for (const auto& t : r.trace) n += t.returned;
  return n;
}
Combo both(Plan p) { return {p, p}; }
constexpr std::array kPlans{Plan::A, Plan::B, Plan::C};

using Conn = std::unique_ptr<PGconn, void (*)(PGconn*)>;
Conn connect(int source, const std::string& role, const std::string& db) {
  const auto pg = env("FEDSQL_PG");
  const bool reader = role.starts_with("reader");
  Conn c(PQconnectdb(std::format("host={}/{} user={} dbname={} passfile={}/{}.pgpass", pg, source, role, db, pg,
                                 reader ? "reader" : "admin").c_str()), PQfinish);
  return c;
}
std::string sqlstate(PGconn* c, const std::string& sql) {
  std::unique_ptr<PGresult, void (*)(PGresult*)> r(PQexec(c, sql.c_str()), PQclear);
  const char* s = PQresultErrorField(r.get(), PG_DIAG_SQLSTATE);
  return s ? s : "";
}
std::string scalar(PGconn* c, const std::string& sql) {
  std::unique_ptr<PGresult, void (*)(PGresult*)> r(PQexec(c, sql.c_str()), PQclear);
  if (PQresultStatus(r.get()) != PGRES_TUPLES_OK || PQntuples(r.get()) != 1) throw std::runtime_error(PQerrorMessage(c));
  return PQgetvalue(r.get(), 0, 0);
}

// A costs 1 ms per 1,000 trades. C always costs 10 ms, so we can check the choice by hand.
CostModel toy_model() {
  CostModel m;
  m.plan[0] = {{0.1, 0.001, 0, 0}, {0.1, 0}, {100, 50}};
  m.plan[1] = {{20, 0, 0.001, 0}, {0.1, 0}, {100, 40}};
  m.plan[2] = {{10, 0, 0, 0}, {0.1, 0}, {100, 40}};
  m.request = {200, 10};
  m.memory = {1e6, 100, 30};
  m.link["none"] = {0, 0};
  m.switch_ms = 1;
  m.stats["w"] = {2000, 0.5, 20};
  return m;
}

}  // namespace

// ------------------------------------------------------------------ P2-01

TEST(P2_01_starter_weighted_ranking_and_row_counts) {
  const auto dir = load_starter("t01_starter");
  CHECK(reference(dir) == "East,100000,280,2\nWest,10000,40,1\n");
  Coordinator c(load_manifest(dir), env("FEDSQL_PG"), "t01_starter");
  const std::array<int64_t, 3> rows{4, 3, 2};
  for (const Plan p : kPlans) {
    const auto r = c.run(query(), fixed_policy(both(p)));
    CHECK(text(r.ranking) == reference(dir));
    CHECK(display_bps(r.ranking[0].totals) == "28.0000" && display_bps(r.ranking[1].totals) == "40.0000");
    CHECK(returned(r) == rows[static_cast<size_t>(p)]);
  }
}

TEST(P2_01_starter_empty_sources_and_empty_selection) {
  const auto dir = dataset("t01_empty", {});
  Coordinator c(load_manifest(dir), env("FEDSQL_PG"), "t01_empty");
  const auto sdir = load_starter("t01_noneligible");
  Coordinator s(load_manifest(sdir), env("FEDSQL_PG"), "t01_noneligible");
  CHECK(reference(dir).empty());
  for (const Plan p : kPlans) {
    CHECK(c.run(query(3), fixed_policy(both(p))).ranking.empty());
    const auto r = s.run(query(1, "absent"), fixed_policy(both(p)));
    CHECK(r.ranking.empty());
    CHECK(returned(r) == (p == Plan::A ? 4 : 0));
  }
}

TEST(P2_01_starter_missing_and_null_keys) {
  const auto dir = dataset("t01_null", {.s0 = "0,1,East,2026-11-15T00:00:00Z,,1000,1\n0,2,East,2026-11-15T00:00:00Z,unknown,1000,1\n", .s1 = ""});
  Coordinator c(load_manifest(dir), env("FEDSQL_PG"), "t01_null");
  CHECK(reference(dir).empty());
  for (const Plan p : kPlans) CHECK(c.run(query(), fixed_policy(both(p))).ranking.empty());
}

TEST(P2_01_starter_duplicate_catalog_id_is_rejected) {
  const auto dir = dataset("t01_dup", {.s0 = "0,1,East,2026-11-15T00:00:00Z,AAA,1000,1\n", .s1 = "", .catalog = "AAA,target\nBBB,other\nAAA,target\n"});
  const auto m = load_manifest(dir);
  THROWS(InvalidInput, "duplicate catalog instrument_id: AAA", Coordinator(m, env("FEDSQL_PG"), "t01_dup"));
}

TEST(P2_01_starter_same_venue_across_sources_keeps_fractions) {
  const auto dir = dataset("t01_split", {.s0 = "0,1,East,2026-11-12T00:00:00Z,AAA,20000,1\n", .s1 = "1,1,East,2026-11-21T00:00:00Z,AAA,10000,4\n"});
  Coordinator c(load_manifest(dir), env("FEDSQL_PG"), "t01_split");
  for (const Plan p : kPlans) {
    const auto r = c.run(query(4), fixed_policy(both(p)));
    CHECK(text(r.ranking) == "East,30000,5,2\n");  // the exact rate is 5/3 bps, but averaging the two rates gives 2.25
    CHECK(display_bps(r.ranking[0].totals) == "1.6667");
  }
  CHECK(reference(dir) == "East,30000,5,2\n");
}

TEST(P2_01_reader_cannot_write) {
  load_starter("t01_perm");
  for (int s = 0; s < kSources; ++s) {
    const auto c = connect(s, std::format("reader_{}", s), "t01_perm");
    CHECK(PQstatus(c.get()) == CONNECTION_OK);
    CHECK(scalar(c.get(), "SELECT count(*) FROM trades") == (s == 0 ? "3" : "2"));
    // Turn off the read-only default to check that permissions alone still block writes.
    CHECK(sqlstate(c.get(), "SET default_transaction_read_only = off").empty());
    CHECK(scalar(c.get(), "SHOW default_transaction_read_only") == "off");
    for (const char* sql : {"INSERT INTO trades VALUES (0,99,'X',now(),'AAA',1,1)", "UPDATE trades SET fee_cents = 1", "DELETE FROM trades",
                            "TRUNCATE trades", "DROP TABLE trades", "ALTER TABLE trades ADD x int", "CREATE TABLE x (i int)", "CREATE TEMP TABLE x (i int)",
                            "CREATE SCHEMA x", "UPDATE dataset_meta SET row_count = 0", "SET ROLE postgres", "COPY trades TO PROGRAM 'true'"}) {
      const auto state = sqlstate(c.get(), sql);
      if (state != "42501") throw std::runtime_error(std::format("reader_{} got '{}' for {}", s, state, sql));
    }
    // Each reader belongs to just one source.
    CHECK(PQstatus(connect(1 - s, std::format("reader_{}", s), "t01_perm").get()) != CONNECTION_OK);
  }
}

TEST(P2_01_generation_reproduces_frozen_manifest_and_totals) {
  const auto root = env("FEDSQL_ROOT") + "/fixtures/frozen/";
  for (const char* run : {"first", "second"}) {
    const auto d = work(std::string("t01_repro_") + run);
    must(env("FEDSQL_BIN") + "/generate h_100k_20_density 100000 20 uniform density 905 20000 " + d);
    CHECK(read_file(d + "/manifest") == read_file(root + "h_100k_20_density.manifest"));
    CHECK(reference(d) == read_file(root + "h_100k_20_density.reference.csv"));
  }
  const auto other = work("t01_repro_other_seed");
  must(env("FEDSQL_BIN") + "/generate h_100k_20_density 100000 20 uniform density 906 20000 " + other);
  CHECK(read_file(other + "/manifest") != read_file(root + "h_100k_20_density.manifest"));
}

TEST(P2_01_source_rejects_invalid_trades) {
  const auto dir = load_starter("t01_checks");
  const auto c = connect(0, "loader_0", "t01_checks");
  CHECK(sqlstate(c.get(), "INSERT INTO trades VALUES (0,9,'X',now(),'AAA',0,1)") == "23514");
  CHECK(sqlstate(c.get(), "INSERT INTO trades VALUES (0,9,'X',now(),'AAA',1,-1)") == "23514");
  CHECK(sqlstate(c.get(), "INSERT INTO trades VALUES (0,1,'X',now(),'AAA',1,1)") == "23505");
}

// ------------------------------------------------------------------ P2-02

TEST(P2_02_all_nine_plan_combinations_match_reference) {
  const auto dir = generated("t02_mix", "20000 20 skewed selectivity", 7);
  const auto want = reference(dir);
  CHECK(split(want, '\n').size() == 21);  // 20 venues, each present on both sources
  Coordinator c(load_manifest(dir), env("FEDSQL_PG"), "t02_mix");
  for (const Plan a : kPlans)
    for (const Plan b : kPlans)
      for (const int n : {1, 7}) CHECK(text(c.run(query(n), fixed_policy({a, b})).ranking) == want);
}

TEST(P2_02_sums_beyond_64_bits_stay_exact) {
  std::string s0, s1;
  for (int i = 1; i <= 3; ++i) {
    s0 += std::format("0,{},Big,2026-11-15T00:00:00Z,AAA,9223372036854775807,9\n", i);
    s1 += std::format("1,{},Big,2026-11-15T00:00:00Z,AAA,9223372036854775807,9\n", i);
  }
  const auto dir = dataset("t02_big", {.s0 = s0, .s1 = s1});
  CHECK(reference(dir) == "Big,55340232221128654842,54,6\n");
  Coordinator c(load_manifest(dir), env("FEDSQL_PG"), "t02_big");
  for (const Plan p : kPlans) CHECK(text(c.run(query(), fixed_policy(both(p))).ranking) == reference(dir));
}

TEST(P2_02_rates_compare_exactly) {
  // Check both halves of the 256-bit product.
  const UInt128 all = ~UInt128{0};
  CHECK((mul_wide(all, all) == Wide{all - 1, 1}));
  CHECK((mul_wide(UInt128{1} << 100, UInt128{1} << 100) == Wide{UInt128{1} << 72, 0}));
  const Int128 e30 = parse_positive128("1000000000000000000000000000000");
  // The cross products are 10^60 and 10^60 - 1. A double calls it a tie.
  const Totals a{e30, e30 - 1, 1}, b{e30 + 1, e30, 1};
  CHECK(compare_rates(a, b) < 0 && compare_rates(b, a) > 0);
  CHECK(compare_rates({30000, 5, 1}, {60000, 10, 1}) == 0);
  const auto r = rank_venues({{"Zed", {200, 2, 1}}, {"Abe", {100, 1, 1}}, {"Low", {1000, 1, 1}}});
  CHECK(r[0].venue == "Low" && r[1].venue == "Abe" && r[2].venue == "Zed");  // tie sorted by venue
  THROWS(InvalidInput, "overflow", checked_add(static_cast<Int128>(all >> 1), 1));
  THROWS(InvalidInput, "overflow", parse_positive128("999999999999999999999999999999999999999999"));
}

TEST(P2_02_intervals_are_disjoint_and_cover_the_window) {
  auto q = query(7);
  CHECK(q.boundary(0) == q.start && q.boundary(7) == q.end);
  for (int i = 0; i < 7; ++i) CHECK(std::abs(q.boundary(i + 1) - q.boundary(i) - (q.end - q.start) / 7) <= 1);
}

TEST(P2_02_refuses_mismatched_inputs) {
  const auto dir = load_starter("t02_refuse");
  const auto m = load_manifest(dir);
  Coordinator c(m, env("FEDSQL_PG"), "t02_refuse");
  auto q = query();
  q.currency = "EUR";
  THROWS(InvalidInput, "currency", c.run(q, fixed_policy(both(Plan::A))));
  q = query();
  std::swap(q.start, q.end);
  THROWS(InvalidInput, "reversed", c.run(q, fixed_policy(both(Plan::A))));
  THROWS(InvalidInput, "expected YYYY", parse_utc("2026-02-30T00:00:00Z"));

  const auto other = dataset("t02_other", {.s0 = "0,1,East,2026-11-15T00:00:00Z,AAA,1000,1\n", .s1 = ""});
  THROWS(InvalidInput, "does not match manifest", Coordinator(m, env("FEDSQL_PG"), "t02_other"));
  // Catch any change to the catalog, schema version or engine version before querying.
  const auto bad = work("t02_tampered");
  fs::create_directories(bad);
  const auto manifest = read_file(dir + "/manifest");
  fs::copy_file(other + "/source0.csv", bad + "/catalog.parquet", fs::copy_options::overwrite_existing);
  write(bad + "/manifest", manifest);
  THROWS(InvalidInput, "catalog checksum mismatch", load_manifest(bad));
  auto swapped = [&](const std::string& from, const std::string& to) {
    auto s = manifest;
    s.replace(s.find(from), from.size(), to);
    write(bad + "/manifest", s);
  };
  swapped("schema_version=1", "schema_version=2");
  THROWS(InvalidInput, "schema_version mismatch", load_manifest(bad));
  swapped("duckdb_version=v2.0.1", "duckdb_version=v1.0.0");
  THROWS(InvalidInput, "duckdb version mismatch", load_manifest(bad));
}

// ------------------------------------------------------------------ P2-03

TEST(P2_03_byte_meter_matches_protocol_trace) {
  load_starter("t03_meter");
  const auto c = connect(0, "reader_0", "t03_meter");
  const auto path = work("t03_trace");
  fs::create_directories(fs::path(path).parent_path());
  FILE* f = std::fopen(path.c_str(), "w");
  PQtrace(c.get(), f);
  PQsetTraceFlags(c.get(), PQTRACE_SUPPRESS_TIMESTAMPS);
  const auto before = net_bytes(PQsocket(c.get()));
  const std::string big(300'000, 'x');
  const char* values[] = {big.c_str()};
  std::unique_ptr<PGresult, void (*)(PGresult*)> r(
      PQexecParams(c.get(), "SELECT repeat($1::text, 3) FROM generate_series(1, 4)", 1, nullptr, values, nullptr, nullptr, 1), PQclear);
  CHECK(PQntuples(r.get()) == 4);
  const auto after = net_bytes(PQsocket(c.get()));
  PQuntrace(c.get());
  std::fclose(f);
  int64_t sent = 0, received = 0;  // libpq logs the direction and length without the type byte
  for (const auto& line : split(read_file(path), '\n')) {
    const auto x = split(line, '\t');
    if (x.size() < 2) continue;
    (x[0] == "F" ? sent : received) += parse_int<int64_t>(x[1]) + 1;
  }
  CHECK(sent > 300'000 && received > 3'600'000);
  CHECK(after.sent - before.sent == sent);
  CHECK(after.received - before.received == received);
}

TEST(P2_03_trace_accounts_request_and_response_bytes) {
  const auto dir = generated("t03_bytes", "20000 90 uniform steady", 11);
  Coordinator c(load_manifest(dir), env("FEDSQL_PG"), "t03_bytes");
  std::array<int64_t, 3> req{}, resp{};
  for (const Plan p : kPlans)
    for (const auto& t : c.run(query(2), fixed_policy(both(p))).trace)
      req[static_cast<size_t>(p)] += t.fetch.request_bytes, resp[static_cast<size_t>(p)] += t.fetch.response_bytes;
  CHECK(req[1] > 4 * 1800 * 11 && req[0] < 4 * 1000);  // 1800 IDs of 7 bytes + 4-byte lengths, four requests
  CHECK(resp[0] > resp[1] && resp[1] > 100 * resp[2]);
}

TEST(P2_03_fit_recovers_known_nonnegative_costs) {
  std::vector<std::vector<double>> x;
  std::vector<double> y;
  for (int i = 1; i <= 30; ++i) {
    x.push_back({1, i * 100.0, i * i * 7.0, 0});
    y.push_back(2 + 0.03 * i * 100 + 0.5 * i * i * 7);
  }
  const auto c = fit_nonnegative(x, y);
  CHECK(std::abs(c[0] - 2) < 0.05 && std::abs(c[1] - 0.03) < 0.001 && std::abs(c[2] - 0.5) < 0.001 && c[3] == 0);
  for (auto& v : y) v = 1;  // best unconstrained slope would be negative or zero
  for (double v : fit_nonnegative(x, y)) CHECK(v >= 0);
}

TEST(P2_03_model_file_round_trips) {
  auto m = toy_model();
  m.switch_ms = 0.1 + 0.2;
  const auto path = work("t03_model");
  fs::create_directories(fs::path(path).parent_path());
  m.save(path);
  const auto n = CostModel::load(path);
  CHECK(n.switch_ms == m.switch_ms && n.plan[0].source == m.plan[0].source && n.stats.at("w").selectivity == 0.5);
  write(path, read_file(path) + "link.bad=nan\n");
  THROWS(InvalidInput, "nonnegative", CostModel::load(path));
}

TEST(P2_03_planner_rejects_infeasible_plan_with_reason) {
  auto m = toy_model();
  m.stats["w"] = {200'000, 0.5, 20};
  m.plan[0].source = {0.1, 0, 0, 0};  // A is by far the fastest but stages 400k rows
  CHECK(Planner(m, "w", "none", 10, 1000 * kMiB).initial(8).chosen == both(Plan::A));
  Planner tight(m, "w", "none", 10, 20 * kMiB);
  const auto d = tight.initial(8);
  CHECK(d.chosen == both(Plan::C));
  CHECK(d.reason.contains("over the memory budget"));
  CHECK(!d.alternatives[0].feasible && d.alternatives[0].peak_bytes > 20 * kMiB && d.alternatives[8].feasible);
  THROWS(ResourceLimit, "plan AA rejected: expected peak", tight.require_feasible(both(Plan::A)));
  THROWS(ResourceLimit, "no plan fits", Planner(m, "w", "none", 10, 4 * kMiB).initial(8));
}

TEST(P2_03_memory_cap_is_enforced_at_run_time) {
  const auto dir = generated("t03_mem", "300000 20 uniform steady", 12);
  Coordinator c(load_manifest(dir), env("FEDSQL_PG"), "t03_mem");
  auto q = query(1);
  q.memory_budget_bytes = 10 * kMiB;
  THROWS(ResourceLimit, "memory cap", c.run(q, fixed_policy(both(Plan::A))));  // without a model, DuckDB enforces the limit
  CHECK(text(c.run(q, fixed_policy(both(Plan::C))).ranking) == reference(dir));  // the light plan still fits
  q.memory_budget_bytes = 4096;
  THROWS(ResourceLimit, "", c.run(q, fixed_policy(both(Plan::C))));
  q.memory_budget_bytes = 256 * kMiB;
  CHECK(text(c.run(q, fixed_policy(both(Plan::A))).ranking) == reference(dir));  // usable afterwards
}

// ------------------------------------------------------------------ P2-03 and P2-05, whole experiment

TEST(P2_03_P2_05_bench_logs_decisions_first_and_report_regenerates) {
  const auto out = work("bench-out"), root = env("FEDSQL_ROOT");
  if (fs::exists(out + "/model")) fs::permissions(out + "/model", fs::perms::owner_write, fs::perm_options::add);
  must(std::format("cd {} && BENCH_SCALE=100 BENCH_REPS=1 BENCH_WARMUPS=1 BENCH_STATE={}/bench BENCH_OUT={} FEDSQL_BIN={} bench/run.sh bench > {}.log 2>&1",
                   root, env("FEDSQL_BIN"), out, env("FEDSQL_BIN"), out));
  const auto rows = [&](const char* f) {
    auto lines = split(read_file(out + "/" + f), '\n');
    std::vector<std::vector<std::string>> t;
    for (const auto& l : lines) if (!l.empty()) t.push_back(split(l, ','));
    t.erase(t.begin());
    return t;
  };
  const auto runs = rows("runs.csv"), decisions = rows("decisions.csv");
  const auto workloads = split(read_file(root + "/fixtures/workloads.csv"), '\n').size() - 2;
  CHECK(runs.size() == workloads * 5 * 2);
  std::set<std::string> logged;
  const auto sha = sha256_file(out + "/model");
  for (const auto& d : decisions) {
    CHECK(d[15] == sha);  // the frozen model never changed
    if (d[3] != "static") continue;
    logged.insert(d[2]);
    CHECK(std::stoll(d[0]) < std::stoll(runs[0][0]) && std::stoll(d[1]) <= std::stoll(runs[0][1]));
  }
  CHECK(logged.size() == workloads);
  for (const auto& r : runs) CHECK(r.back() == "1");  // every answer equals the independent reference

  const auto first = read_file(out + "/report.md");
  CHECK(first.contains("Worst selection error") && first.contains("Differences: 0."));
  write(out + "/report.md", "gone");
  must(env("FEDSQL_BIN") + "/fedsql_bench report " + out);
  CHECK(read_file(out + "/report.md") == first);
  // One wrong answer fails the run, however good the average looks.
  const auto bad = work("bench-bad");
  auto text = read_file(out + "/runs.csv");
  text[text.size() - 2] = '0';
  write(bad + "/runs.csv", text);
  CHECK(shell(env("FEDSQL_BIN") + "/fedsql_bench report " + bad + " 2>/dev/null") != 0);
  CHECK(read_file(bad + "/report.md").contains("Differences: 1."));
}

// ------------------------------------------------------------------ P2-04

TEST(P2_04_scripted_cost_reversal_switches_once) {
  // Plan A costs 2.1 ms for sparse intervals and 40.1 ms for dense ones. Plan C always costs 10 ms.
  Planner p(toy_model(), "w", "none", 10, 1000 * kMiB);
  CHECK(p.initial(8).chosen == both(Plan::A));
  const auto sparse = Observation{.plan = Plan::A, .scanned = 2000, .matched = 1000, .returned = 2000, .path_ms = 2.1};
  const auto dense = Observation{.plan = Plan::A, .scanned = 40'000, .matched = 20'000, .returned = 40'000, .path_ms = 40.1};
  for (int i = 1; i <= 3; ++i) CHECK(p.at_boundary(i, 8, both(Plan::A), {sparse, sparse}).chosen == both(Plan::A));
  const auto d = p.at_boundary(4, 8, both(Plan::A), {dense, dense});
  CHECK(d.chosen == both(Plan::C) && d.reason.starts_with("switch") && d.alternatives.size() == 9);
  const auto after = Observation{.plan = Plan::C, .scanned = {}, .matched = 20'000, .returned = 20, .path_ms = 10};
  for (int i = 5; i < 8; ++i) CHECK(p.at_boundary(i, 8, both(Plan::C), {after, after}).chosen == both(Plan::C));
}

TEST(P2_04_stationary_control_and_margin_hold_the_plan) {
  Planner p(toy_model(), "w", "none", 10, 1000 * kMiB);
  (void)p.initial(8);
  // Doubling or halving the runtime from noise alone should leave the plan unchanged.
  for (int i = 1; i < 8; ++i) {
    const Observation o{.plan = Plan::A, .scanned = 2000 + i, .matched = 1000, .returned = 2000 + i, .path_ms = i % 2 ? 1.05 : 4.2};
    CHECK(p.at_boundary(i, 8, both(Plan::A), {o, o}).chosen == both(Plan::A));
  }
  // One interval left. Saving 2.1 ms cannot cover the 1 ms switch and 2 ms margin.
  const Observation o{.plan = Plan::A, .scanned = 12'000, .matched = 6000, .returned = 12'000, .path_ms = 12.1};
  Planner late(toy_model(), "w", "none", 10, 1000 * kMiB), early(toy_model(), "w", "none", 10, 1000 * kMiB);
  const auto stay = late.at_boundary(7, 8, both(Plan::A), {o, o});
  CHECK(stay.chosen == both(Plan::A) && stay.reason.starts_with("stay"));
  CHECK(early.at_boundary(1, 8, both(Plan::A), {o, o}).chosen == both(Plan::C));  // seven intervals make the switch worthwhile
}

TEST(P2_04_plan_that_stops_fitting_is_abandoned) {
  auto m = toy_model();
  m.plan[0].source = {0.1, 0, 0, 0};  // A is still fastest but exceeds the memory limit
  Planner p(m, "w", "none", 10, 12 * kMiB);
  CHECK(p.initial(8).chosen == both(Plan::A));
  const Observation o{.plan = Plan::A, .scanned = 40'000, .matched = 20'000, .returned = 40'000, .path_ms = 0.1};
  const auto d = p.at_boundary(4, 8, both(Plan::A), {o, o});
  CHECK(d.chosen != both(Plan::A) && d.reason.contains("no longer fits"));
}

TEST(P2_04_reversal_switches_on_real_sources_and_control_does_not) {
  const auto m = [] {
    auto x = toy_model();
    x.link["none"] = {0, 0};
    x.stats["w"] = {250, 0.9, 20};  // 10% of 20000 trades over 2 sources x 4 intervals
    x.plan[0].source = {0.1, 0.01, 0, 0};
    x.plan[2].source = {10, 0, 0, 0};
    return x;
  }();
  for (const bool reversal : {true, false}) {
    const std::string name = reversal ? "t04_reversal" : "t04_control";
    // Keep the control at the same density as the first half of the reversal.
    const auto dir = generated(name, reversal ? "20000 90 uniform density" : "4000 90 uniform steady", 21);
    Coordinator c(load_manifest(dir), env("FEDSQL_PG"), name);
    const auto q = query(8);
    std::vector<Decision> log;
    const Planner planner(m, "w", "none", c.eligible_count("target"), q.memory_budget_bytes);
    const auto r = c.run(q, planned_policy(planner, 8, true, [&](const Decision& d) { log.push_back(d); }));
    CHECK(log.size() == 8);  // one decision before each interval, never inside one
    CHECK(text(r.ranking) == reference(dir));
    CHECK(r.combos.size() == 8 && r.combos[0] == both(Plan::A));
    CHECK(r.switches == (reversal ? 1 : 0));
    if (reversal) CHECK(r.combos[4] == both(Plan::A) && r.combos[5] == both(Plan::C) && r.transition_ms > 0);
    CHECK(c.run(q, planned_policy(planner, 8, false, nullptr)).switches == 0);
  }
}

TEST(P2_04_repeated_interval_never_changes_totals) {
  Merger m(2);
  const std::vector<Partial> first{{0, 0, "East", {100, 1, 1}}, {0, 0, "West", {50, 2, 1}}};
  CHECK(m.complete(0, 0, first));
  THROWS(Error, "incomplete", m.finish());
  CHECK(m.complete(1, 0, {{1, 0, "East", {10, 1, 1}}}));
  CHECK(m.complete(0, 1, {}));
  THROWS(Error, "incomplete", m.finish());  // three out of four is still one short
  // If one row fails, discard the whole partition and leave it open for a retry.
  THROWS(InvalidInput, "positive", m.complete(1, 1, {{1, 1, "East", {1000, 1, 1}}, {1, 1, "West", {0, 1, 1}}}));
  CHECK(m.complete(1, 1, {}));
  const auto want = m.finish();
  CHECK(!m.complete(0, 0, first));
  CHECK(!m.complete(0, 0, {{0, 0, "East", {999, 9, 9}}}));
  CHECK(m.finish() == want && want[0].venue == "East" && want[0].totals == (Totals{110, 2, 2}));
  THROWS(InvalidInput, "outside", m.complete(2, 0, {}));
}

TEST(P2_04_delayed_second_source_times_out_then_retries) {
  const auto dir = generated("t04_retry", "4000 20 uniform steady", 31);
  const auto want = reference(dir);
  Coordinator c(load_manifest(dir), env("FEDSQL_PG"), "t04_retry");
  auto q = query(4);
  q.attempt_timeout_ms = 1000;
  for (const Plan p : kPlans) {
    // Hold an exclusive lock in another session long enough for the first attempt on source 1 to time out.
    const auto lock = connect(1, "loader_1", "t04_retry");
    CHECK(sqlstate(lock.get(), "BEGIN").empty() && sqlstate(lock.get(), "LOCK TABLE trades IN ACCESS EXCLUSIVE MODE").empty());
    q.max_attempts = 10;
    std::jthread release([&] { std::this_thread::sleep_for(1500ms); PQclear(PQexec(lock.get(), "COMMIT")); });
    const auto r = c.run(q, fixed_policy(both(p)));
    release.join();
    CHECK(text(r.ranking) == want);
    CHECK(r.trace[0].source == 0 && r.trace[0].attempts == 1);  // retry only the stalled source
    CHECK(r.trace[1].source == 1 && r.trace[1].attempts >= 2);
  }
  const auto lock = connect(1, "loader_1", "t04_retry");
  CHECK(sqlstate(lock.get(), "BEGIN").empty() && sqlstate(lock.get(), "LOCK TABLE trades IN ACCESS EXCLUSIVE MODE").empty());
  q.max_attempts = 2;
  THROWS(Error, "gave up after 2 attempts", c.run(q, fixed_policy(both(Plan::C))));  // never return source 0's totals alone
  // Check that the server stopped running the timed-out queries.
  const auto admin = connect(1, "postgres", "postgres");
  std::string active;
  for (int i = 0; i < 50 && active != "0"; ++i) {
    std::this_thread::sleep_for(100ms);
    active = scalar(admin.get(), "SELECT count(*) FROM pg_stat_activity WHERE datname = 't04_retry' AND usename = 'reader_1' AND state = 'active'");
  }
  CHECK(active == "0");
  CHECK(sqlstate(lock.get(), "COMMIT").empty());
  CHECK(text(c.run(q, fixed_policy(both(Plan::C))).ranking) == want);
}

TEST(P2_04_lost_connection_mid_stream_retries_exactly) {
  const auto dir = generated("t04_kill", "200000 90 uniform steady", 32);
  Coordinator c(load_manifest(dir), env("FEDSQL_PG"), "t04_kill");
  const auto admin = connect(0, "postgres", "postgres");
  std::atomic<bool> done = false;
  std::atomic<int> killed = 0;
  std::jthread killer([&] {  // stop the PostgreSQL backend while it streams rows
    while (!done && killed < 2) {
      const auto n = std::stoi(scalar(admin.get(), "SELECT count(pg_terminate_backend(pid)) FROM pg_stat_activity WHERE datname = 't04_kill' "
                                                   "AND usename = 'reader_0' AND state = 'active' AND query LIKE '%FROM trades%'"));
      killed += n;
      std::this_thread::sleep_for(n ? 200ms : 2ms);
    }
  });
  auto q = query(2);
  q.max_attempts = 5;
  const auto r = c.run(q, fixed_policy(both(Plan::A)));
  done = true;
  killer.join();
  CHECK(killed >= 1);
  int attempts = 0;
  for (const auto& t : r.trace) attempts += t.attempts;
  CHECK(attempts > 4);
  CHECK(text(r.ranking) == reference(dir));
}

TEST(P2_04_cancellation_returns_no_ranking) {
  const auto dir = generated("t04_cancel", "4000 20 uniform steady", 33);
  Coordinator c(load_manifest(dir), env("FEDSQL_PG"), "t04_cancel");
  for (const bool in_delay : {true, false}) {
    const auto lock = connect(1, "loader_1", "t04_cancel");
    if (!in_delay) CHECK(sqlstate(lock.get(), "BEGIN").empty() && sqlstate(lock.get(), "LOCK TABLE trades IN ACCESS EXCLUSIVE MODE").empty());
    std::stop_source stop;
    RunOptions opt{.sim = [&](int s, int, int) { return SimDelay{in_delay && s == 1 ? 30'000.0 : 0.0, 0}; }, .stop = stop.get_token()};
    std::jthread later([&] { std::this_thread::sleep_for(300ms); stop.request_stop(); });
    const auto t0 = Clock::now();
    THROWS(Cancelled, "cancelled", c.run(query(2), fixed_policy(both(Plan::B)), opt));
    CHECK(ms_since(t0) < 5000);
  }
  CHECK(text(c.run(query(2), fixed_policy(both(Plan::B))).ranking) == reference(dir));  // the coordinator recovers
}

int main(int argc, char** argv) {
  if (argc != 2 || !tests().contains(argv[1])) {
    for (const auto& [name, f] : tests()) std::cout << name << "\n";
    return argc == 1 ? 0 : 2;
  }
  try {
    tests().at(argv[1])();
    std::cout << "ok " << argv[1] << "\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL " << argv[1] << ": " << e.what() << "\n";
    return 1;
  }
}
