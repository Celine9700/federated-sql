// Compute the reference ranking independently of the planner and executor.
// Read the CSV files directly and use checked 128-bit sums and products. No SQL or Parquet.
//   reference DIR START_UTC END_UTC CATEGORY
// Prints venue,value_sum,fee_sum,row_count, cheapest exact rate first, ties by venue.
#include <algorithm>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

using I128 = __int128;
struct Row { std::string venue; I128 value = 0, fee = 0; long long count = 0; };

static std::string text(I128 v) {
  std::string s;
  do s.insert(s.begin(), char('0' + int(v % 10))); while (v /= 10);
  return s;
}
static void add(I128& a, I128 b) {
  if (__builtin_add_overflow(a, b, &a)) throw std::overflow_error("sum overflow");
}
static I128 mul(I128 a, I128 b) {  // fail on overflow
  I128 r;
  if (__builtin_mul_overflow(a, b, &r)) throw std::overflow_error("product overflow");
  return r;
}
static std::vector<std::string> fields(const std::string& line) {
  std::vector<std::string> f(1);
  for (char c : line) if (c == ',') f.emplace_back(); else f.back() += c;
  return f;
}
// Pad UTC timestamps to six fractional digits so a string comparison gives time order.
static std::string stamp(std::string s) {
  if (s.empty() || s.back() != 'Z') throw std::runtime_error("timestamp is not UTC: " + s);
  s.pop_back();
  if (s.size() == 19) s += '.';
  s.resize(26, '0');
  return s;
}

int main(int argc, char** argv) try {
  if (argc != 5) throw std::runtime_error("usage: reference DIR START END CATEGORY");
  const std::string dir = argv[1], lo = stamp(argv[2]), hi = stamp(argv[3]), category = argv[4];
  std::string line;
  std::unordered_map<std::string, std::string> catalog;
  std::ifstream cat(dir + "/catalog.csv");
  if (!std::getline(cat, line)) throw std::runtime_error("no catalog");
  while (std::getline(cat, line)) {
    const auto f = fields(line);
    if (f.size() != 2 || !catalog.emplace(f[0], f[1]).second) throw std::runtime_error("bad catalog row " + line);
  }
  std::unordered_map<std::string, Row> totals;
  for (const char* name : {"/source0.csv", "/source1.csv"}) {
    std::ifstream in(dir + name);
    if (!std::getline(in, line)) throw std::runtime_error("no source export");
    while (std::getline(in, line)) {
      const auto f = fields(line);
      if (f.size() != 7) throw std::runtime_error("bad trade " + line);
      const auto at = stamp(f[3]);
      const auto c = catalog.find(f[4]);
      if (at < lo || at >= hi || c == catalog.end() || c->second != category) continue;
      const long long value = std::stoll(f[5]), fee = std::stoll(f[6]);
      if (value <= 0 || fee <= 0) throw std::runtime_error("nonpositive amount " + line);
      Row& r = totals[f[2]];
      add(r.value, value);
      add(r.fee, fee);
      ++r.count;
    }
  }
  std::vector<Row> out;
  for (auto& [v, r] : totals) { r.venue = v; out.push_back(r); }
  std::sort(out.begin(), out.end(), [](const Row& a, const Row& b) {
    const I128 x = mul(a.fee, b.value), y = mul(b.fee, a.value);
    return x != y ? x < y : a.venue < b.venue;
  });
  for (const auto& r : out)
    std::cout << r.venue << ',' << text(r.value) << ',' << text(r.fee) << ',' << r.count << '\n';
} catch (const std::exception& e) {
  std::cerr << "reference: " << e.what() << "\n";
  return 1;
}
