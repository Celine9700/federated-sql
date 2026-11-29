// Generate the same synthetic trades for a given seed.
//   generate NAME ROWS SELECTIVITY_PCT uniform|skewed steady|density|selectivity SEED INSTRUMENTS OUT_DIR
//   generate --seal DIR NAME      builds catalog.parquet + manifest from existing CSV exports
// With `density`, the first half of the window gets 10% of the trades and the second gets 90%.
// With `selectivity`, the eligible share changes from S to 100 - S at the midpoint.
#include <filesystem>
#include <format>
#include <iostream>
#include "catalog/catalog.hpp"

using namespace fedsql;
namespace {

struct SplitMix {  // integer math keeps the sequence stable across standard libraries
  uint64_t s;
  uint64_t next() {
    uint64_t z = (s += 0x9e3779b97f4a7c15);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9;
    z = (z ^ (z >> 27)) * 0x94d049bb133111eb;
    return z ^ (z >> 31);
  }
  uint64_t below(uint64_t n) { return static_cast<uint64_t>((static_cast<UInt128>(next()) * n) >> 64); }
};

constexpr std::string_view kStart = "2026-11-01T00:00:00Z", kEnd = "2026-12-01T00:00:00Z";

int64_t count_rows(const std::string& path) {
  const auto text = read_file(path);
  return std::ranges::count(text, '\n') - 1;  // header
}

void seal(const std::string& dir, const std::string& name, const std::string& params) {
  const DuckDb db;
  const DuckConn c(db);
  c.exec("SET threads=1");  // stable row group layout
  if (dir.find('\'') != dir.npos) throw InvalidInput("quote in path");
  c.exec("COPY (SELECT * FROM read_csv('" + dir + "/catalog.csv', header=true, auto_detect=false, "
         "columns={'instrument_id':'VARCHAR','category':'VARCHAR'}) ORDER BY ALL) TO '" + dir +
         "/catalog.parquet' (FORMAT parquet)");
  std::ofstream out(dir + "/manifest", std::ios::binary);
  out << "# Synthetic dataset. Immutable once frozen.\nname=" << name << "\nschema_version=" << kSchemaVersion
      << "\nduckdb_version=" << kDuckDbVersion << "\ncurrency=USD\nstart_utc=" << kStart << "\nend_utc=" << kEnd
      << "\n" << params;
  for (int s = 0; s < kSources; ++s) {
    const auto p = std::format("{}/source{}.csv", dir, s);
    out << "rows" << s << "=" << count_rows(p) << "\nsha256_source" << s << "=" << sha256_file(p) << "\n";
  }
  out << "sha256_catalog_csv=" << sha256_file(dir + "/catalog.csv")
      << "\nsha256_catalog_parquet=" << sha256_file(dir + "/catalog.parquet") << "\n";
  if (!out.flush()) throw Error("cannot write manifest");
}

void generate(std::span<char*> a) {
  const std::string name = a[0], skew = a[3], shape = a[4], dir = a[7];
  const auto rows = parse_int<int64_t>(a[1]);
  const auto sel = parse_int<uint64_t>(a[2]), seed = parse_int<uint64_t>(a[5]), inst = parse_int<uint64_t>(a[6]);
  if (rows < 2 || sel < 1 || sel > 99 || inst < 100 || (skew != "uniform" && skew != "skewed") ||
      (shape != "steady" && shape != "density" && shape != "selectivity"))
    throw InvalidInput("bad generator arguments");
  std::filesystem::create_directories(dir);
  const uint64_t eligible = std::max<uint64_t>(1, inst * sel / 100);
  {
    std::ofstream cat(dir + "/catalog.csv", std::ios::binary);
    cat << "instrument_id,category\n";
    for (uint64_t i = 0; i < inst; ++i)
      cat << std::format("I{:06},{}\n", i, i < eligible ? "target" : "other");
    if (!cat.flush()) throw Error("cannot write catalog");
  }
  const auto t0 = parse_utc(kStart), t1 = parse_utc(kEnd), mid = t0 + (t1 - t0) / 2;
  SplitMix rng{seed};
  const auto pick = [&](uint64_t n) {  // take the smallest of eight draws to favor low IDs in skewed data
    uint64_t v = rng.below(n);
    if (skew == "skewed") for (int i = 0; i < 7; ++i) v = std::min(v, rng.below(n));
    return v;
  };
  for (int s = 0; s < kSources; ++s) {
    std::ofstream out(std::format("{}/source{}.csv", dir, s), std::ios::binary);
    out << "source_id,trade_id,venue,traded_at,instrument_id,value_cents,fee_cents\n";
    const int64_t n = rows / kSources + (s == 0 ? rows % kSources : 0);
    const int64_t first = shape == "density" ? n / 10 : n / 2;
    for (int64_t i = 0; i < n; ++i) {
      const bool late = i >= first;
      const int64_t k = late ? i - first : i, m = late ? n - first : first;
      Micros at = (late ? mid : t0) + static_cast<Micros>(Int128{mid - t0} * k / m);
      if (i % 1000 == 999) at = i % 2000 == 999 ? t1 : t0 - 1;  // alternate between the end and one microsecond before the start
      const uint64_t share = shape == "selectivity" && late ? 100 - sel : sel;
      std::string id;
      if (rng.below(100) < share) id = std::format("I{:06}", pick(eligible));
      else if (const auto r = rng.below(100); r >= 2) id = std::format("I{:06}", eligible + pick(inst - eligible));
      else if (r == 1) id = "UNKNOWN";  // r == 0 leaves a null instrument
      const auto venue = rng.below(20);
      const int64_t value = 1 + static_cast<int64_t>(rng.below(1'000'000));
      const int64_t fee = 1 + value * static_cast<int64_t>(10 + venue + rng.below(20)) / 10'000;
      using namespace std::chrono;
      out << std::format("{},{},V{:02},{:%FT%TZ},{},{},{}\n", s, i + 1, venue,
                         sys_time<microseconds>{microseconds{at}}, id, value, fee);
    }
    if (!out.flush()) throw Error("cannot write source export");
  }
  seal(dir, name, std::format("seed={}\ntrades={}\nselectivity_pct={}\nskew={}\nshape={}\ninstruments={}\n",
                              seed, rows, sel, skew, shape, inst));
}

}  // namespace

int main(int argc, char** argv) try {
  if (argc == 4 && std::string(argv[1]) == "--seal") seal(argv[2], argv[3], "");
  else if (argc == 9) generate({argv + 1, 8});
  else throw InvalidInput("usage: generate NAME ROWS SEL uniform|skewed steady|density|selectivity SEED "
                          "INSTRUMENTS OUT | --seal DIR NAME");
} catch (const std::exception& e) {
  std::cerr << "generate: " << e.what() << "\n";
  return 1;
}
