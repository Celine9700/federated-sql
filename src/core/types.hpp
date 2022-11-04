// Types and arithmetic shared by the planner and executor.
#pragma once
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <compare>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fedsql {

using Int128 = __int128;
using UInt128 = unsigned __int128;
inline constexpr int kSources = 2;

struct Error : std::runtime_error { using runtime_error::runtime_error; };
struct InvalidInput : Error { using Error::Error; };
struct ResourceLimit : Error { using Error::Error; };
struct Cancelled : Error { using Error::Error; };
struct Retryable : Error { using Error::Error; };       // lost connection, server shutdown
struct AttemptTimeout : Retryable { using Retryable::Retryable; };

inline Int128 checked_add(Int128 a, Int128 b) {
  Int128 r;
  if (__builtin_add_overflow(a, b, &r)) throw InvalidInput("128-bit sum overflow");
  return r;
}

inline std::string to_string(Int128 v) {
  if (v == 0) return "0";
  const bool neg = v < 0;
  UInt128 u = neg ? -static_cast<UInt128>(v) : static_cast<UInt128>(v);
  std::string s;
  for (; u; u /= 10) s += static_cast<char>('0' + static_cast<int>(u % 10));
  if (neg) s += '-';
  std::ranges::reverse(s);
  return s;
}

inline Int128 parse_positive128(std::string_view s) {
  if (s.empty()) throw InvalidInput("empty integer");
  Int128 v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') throw InvalidInput("not a positive integer: " + std::string(s));
    if (__builtin_mul_overflow(v, Int128{10}, &v)) throw InvalidInput("128-bit overflow");
    v = checked_add(v, c - '0');
  }
  if (v == 0) throw InvalidInput("expected a positive integer");
  return v;
}

template <class T>
T parse_int(std::string_view s) {
  T v{};
  auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || p != s.data() + s.size())
    throw InvalidInput("not an integer: " + std::string(s));
  return v;
}

struct Totals {
  Int128 value = 0, fee = 0;
  int64_t rows = 0;
  bool operator==(const Totals&) const = default;
};

// Totals in cents can exceed 64 bits. Multiplying two of them can overflow
// even a 128-bit integer, so keep both halves of the 256-bit product.
struct Wide { UInt128 hi, lo; auto operator<=>(const Wide&) const = default; };
inline Wide mul_wide(UInt128 a, UInt128 b) {
  constexpr UInt128 mask = ~uint64_t{0};
  const UInt128 a0 = a & mask, a1 = a >> 64, b0 = b & mask, b1 = b >> 64;
  const UInt128 p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0;
  const UInt128 mid = (p00 >> 64) + (p01 & mask) + (p10 & mask);
  return {a1 * b1 + (p01 >> 64) + (p10 >> 64) + (mid >> 64), (mid << 64) | (p00 & mask)};
}

// Compare fee/value ratios by cross multiplication. Both denominators are positive.
inline std::strong_ordering compare_rates(const Totals& a, const Totals& b) {
  return mul_wide(static_cast<UInt128>(a.fee), static_cast<UInt128>(b.value)) <=>
         mul_wide(static_cast<UInt128>(b.fee), static_cast<UInt128>(a.value));
}

struct Ranked { std::string venue; Totals totals; bool operator==(const Ranked&) const = default; };

// Sort by lowest fee rate, then by the bytes of the venue name.
inline std::vector<Ranked> rank_venues(const std::map<std::string, Totals>& totals) {
  std::vector<Ranked> out;
  for (const auto& [v, t] : totals) out.push_back({v, t});
  std::ranges::sort(out, [](const Ranked& a, const Ranked& b) {
    const auto c = compare_rates(a.totals, b.totals);
    return c != 0 ? c < 0 : a.venue < b.venue;
  });
  return out;
}

// Round half up to four decimal places for display. Rankings use the exact ratios.
inline std::string display_bps(const Totals& t) {
  Int128 n;
  if (__builtin_mul_overflow(t.fee, Int128{100'000'000}, &n)) throw InvalidInput("rate too large");
  const Int128 q = checked_add(n, t.value / 2) / t.value;
  std::string frac = to_string(q % 10000);
  return to_string(q / 10000) + "." + std::string(4 - frac.size(), '0') + frac;
}

enum class Plan : uint8_t { A, B, C };
using Combo = std::array<Plan, kSources>;  // one plan per source
inline char plan_char(Plan p) { return static_cast<char>('A' + static_cast<int>(p)); }
inline std::string combo_name(const Combo& c) { return {plan_char(c[0]), plan_char(c[1])}; }

using Micros = int64_t;  // UTC microseconds since the Unix epoch

inline Micros parse_utc(std::string_view s) {  // strictly YYYY-MM-DDTHH:MM:SSZ
  const std::string bad = "expected YYYY-MM-DDTHH:MM:SSZ, got " + std::string(s);
  if (s.size() != 20 || s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' ||
      s[16] != ':' || s[19] != 'Z')
    throw InvalidInput(bad);
  using namespace std::chrono;
  const year_month_day d{year{parse_int<int>(s.substr(0, 4))}, month{parse_int<unsigned>(s.substr(5, 2))},
                         day{parse_int<unsigned>(s.substr(8, 2))}};
  const auto h = parse_int<unsigned>(s.substr(11, 2)), m = parse_int<unsigned>(s.substr(14, 2)),
             sec = parse_int<unsigned>(s.substr(17, 2));
  if (!d.ok() || h > 23 || m > 59 || sec > 59) throw InvalidInput(bad);
  return duration_cast<microseconds>(sys_days{d}.time_since_epoch()).count() +
         (int64_t{h} * 3600 + m * 60 + sec) * 1'000'000;
}

struct Query {
  Micros start = 0, end = 0;  // include start, exclude end
  std::string category, currency;
  int64_t memory_budget_bytes = 0;
  int intervals = 8;
  int attempt_timeout_ms = 60'000;
  int max_attempts = 3;

  void validate() const {
    if (start >= end) throw InvalidInput("query interval is empty or reversed");
    if (category.empty()) throw InvalidInput("category is required");
    if (currency.size() != 3) throw InvalidInput("currency must be a three-letter code");
    if (memory_budget_bytes <= 0) throw InvalidInput("memory budget must be positive");
    if (intervals < 1 || intervals > 1024 || end - start < intervals)
      throw InvalidInput("interval count out of range");
    if (attempt_timeout_ms < 1 || max_attempts < 1) throw InvalidInput("bad retry settings");
  }
  // Cover the entire window once. Interval lengths differ by at most one microsecond.
  Micros boundary(int i) const {
    return start + static_cast<Micros>(Int128{end - start} * i / intervals);
  }
};

using Clock = std::chrono::steady_clock;
inline double ms_since(Clock::time_point t) {
  return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

}  // namespace fedsql
