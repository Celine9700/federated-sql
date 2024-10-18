#include "executor/pg_source.hpp"
#include <poll.h>
#include <condition_variable>
#include <cstring>
#include <format>
#include <mutex>

namespace fedsql {
namespace {

constexpr Oid kText = 25, kInt8 = 20, kTextArray = 1009;

// Keep table and column names fixed. Pass every input to PostgreSQL as a parameter.
#define TRADES_IN_WINDOW " FROM trades WHERE traded_at >= $1::timestamptz AND traded_at < $2::timestamptz"
constexpr const char* kSql[] = {
    "SELECT venue, instrument_id, value_cents, fee_cents" TRADES_IN_WINDOW,
    "SELECT venue, value_cents, fee_cents" TRADES_IN_WINDOW " AND instrument_id = ANY($3)",
    "SELECT venue, sum(value_cents)::text, sum(fee_cents)::text, count(*)" TRADES_IN_WINDOW
    " AND instrument_id = ANY($3) GROUP BY venue"};
#undef TRADES_IN_WINDOW
const std::vector<Oid> kTypes[] = {{kText, kText, kInt8, kInt8}, {kText, kInt8, kInt8}, {kText, kText, kText, kInt8}};

struct Clear { void operator()(PGresult* r) const { PQclear(r); } };
using Result = std::unique_ptr<PGresult, Clear>;

std::string first_line(const char* s) {
  const std::string t = s ? s : "";
  return t.substr(0, t.find('\n'));
}

[[noreturn]] void throw_pg(PGconn* c, const PGresult* r, int source) {
  const char* state = r ? PQresultErrorField(r, PG_DIAG_SQLSTATE) : nullptr;
  const std::string code = state ? state : "";
  const std::string msg = std::format("source {}: {} {}", source, code, first_line(r ? PQresultErrorMessage(r) : PQerrorMessage(c)));
  // Retry dropped connections, server shutdowns and serialization failures.
  if (PQstatus(c) != CONNECTION_OK || code.starts_with("08") || code.starts_with("57P") || code.starts_with("40"))
    throw Retryable(msg);
  throw Error(msg);
}

uint64_t load_be(const char* p, int n) {
  uint64_t v = 0;
  for (int i = 0; i < n; ++i) v = v << 8 | static_cast<unsigned char>(p[i]);
  return v;
}
void put_be32(std::string& s, uint32_t v) {
  for (int shift = 24; shift >= 0; shift -= 8) s += static_cast<char>(v >> shift);
}

}  // namespace

SimDelay sim_profile(const std::string& name) {
  if (name == "none") return {};
  if (name == "low") return {0.5, 5};
  if (name == "high") return {20, 100};
  throw InvalidInput("unknown simulated delay profile: " + name);
}

std::string encode_text_array(const std::vector<std::string>& ids) {
  std::string s;
  put_be32(s, ids.empty() ? 0 : 1);  // dimensions
  put_be32(s, 0);                    // no nulls
  put_be32(s, kText);
  if (ids.empty()) return s;
  put_be32(s, static_cast<uint32_t>(ids.size()));
  put_be32(s, 1);  // lower bound
  for (const auto& id : ids) {
    put_be32(s, static_cast<uint32_t>(id.size()));
    s += id;
  }
  if (s.size() > (size_t{1} << 29)) throw ResourceLimit("eligible ID parameter exceeds 512 MiB");
  return s;
}

std::string_view pg_text(const PGresult* r, int col) {
  if (PQgetisnull(r, 0, col)) throw InvalidInput("unexpected null from source");
  return {PQgetvalue(r, 0, col), static_cast<size_t>(PQgetlength(r, 0, col))};
}
int64_t pg_int64(const PGresult* r, int col) {
  if (PQgetisnull(r, 0, col) || PQgetlength(r, 0, col) != 8) throw InvalidInput("bad int8 from source");
  return static_cast<int64_t>(load_be(PQgetvalue(r, 0, col), 8));
}

void PgSource::ensure_connected(const Manifest& m) {
  if (conn_ && PQstatus(conn_.get()) == CONNECTION_OK) return;
  conn_.reset(PQconnectdb((conninfo_ + " connect_timeout=5 options='-c default_transaction_read_only=on "
                           "-c timezone=UTC -c max_parallel_workers_per_gather=0'").c_str()));
  PGconn* c = conn_.get();
  if (PQstatus(c) != CONNECTION_OK) throw Retryable(std::format("source {}: {}", id_, first_line(PQerrorMessage(c))));
  if (PQserverVersion(c) / 10000 != 16 || PQlibVersion() / 10000 != 16)
    throw InvalidInput(std::format("source {}: expected PostgreSQL 16 client and server", id_));
  const Result r(PQexec(c, "SELECT manifest_sha256, schema_version, source_id, row_count FROM dataset_meta"));
  if (PQresultStatus(r.get()) != PGRES_TUPLES_OK) throw_pg(c, r.get(), id_);
  const std::string rows = std::to_string(m.rows[static_cast<size_t>(id_)]);
  if (PQntuples(r.get()) != 1 || PQgetvalue(r.get(), 0, 0) != m.sha256 ||
      PQgetvalue(r.get(), 0, 1) != std::to_string(kSchemaVersion) ||
      PQgetvalue(r.get(), 0, 2) != std::to_string(id_) || PQgetvalue(r.get(), 0, 3) != rows)
    throw InvalidInput(std::format("source {}: loaded dataset does not match manifest {}", id_, m.name));
  if (PQsetnonblocking(c, 1) != 0) throw_pg(c, nullptr, id_);
}

// Poll every 10 ms for cancellation. An eventfd could wake us sooner.
void PgSource::wait(const FetchRequest& r, short events) const {
  pollfd p{PQsocket(conn_.get()), events, 0};
  for (;;) {
    if (r.stop.stop_requested()) throw Cancelled("query cancelled");
    if (Clock::now() >= r.deadline) throw AttemptTimeout(std::format("source {}: attempt timed out", id_));
    const int n = poll(&p, 1, 10);
    if (n > 0) return;
    if (n < 0 && errno != EINTR) throw Error("poll failed");
  }
}

void PgSource::cancel_running() const {
  if (!conn_ || PQstatus(conn_.get()) != CONNECTION_OK || PQtransactionStatus(conn_.get()) != PQTRANS_ACTIVE) return;
  // PQcancel waits for the local server. libpq 17 offers an async alternative.
  if (PGcancel* c = PQgetCancel(conn_.get())) {
    char err[256];
    PQcancel(c, err, sizeof err);  // we close the connection even if cancellation fails
    PQfreeCancel(c);
  }
}

void PgSource::fetch(const FetchRequest& r, FetchStats& stats, const std::function<void(const PGresult*)>& on_row) {
  if (!conn_) throw Retryable(std::format("source {}: not connected", id_));
  const int fd = PQsocket(conn_.get());
  const auto before = net_bytes(fd);
  const auto t0 = Clock::now();
  int64_t bytes = 0;
  const auto account = [&] {
    const auto after = net_bytes(fd);
    stats.request_bytes += after.sent - before.sent;
    stats.response_bytes += after.received - before.received;
    bytes = after.sent - before.sent + after.received - before.received;
    stats.source_ms += ms_since(t0);
  };
  try {
    stream(r, on_row);
  } catch (...) {
    account();
    cancel_running();
    disconnect();  // keep late rows out of the next attempt
    throw;
  }
  account();
  const double ms = r.sim.request_ms + r.sim.ms_per_mib * static_cast<double>(bytes) / (1 << 20);
  if (ms <= 0) return;
  const auto t1 = Clock::now();
  const auto until = t1 + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(ms));
  std::mutex mu;
  std::condition_variable_any cv;
  std::unique_lock lock(mu);
  cv.wait_until(lock, r.stop, std::min(until, r.deadline), [] { return false; });
  stats.link_ms += ms_since(t1);
  if (r.stop.stop_requested()) throw Cancelled("query cancelled");
  if (until > r.deadline) throw AttemptTimeout(std::format("source {}: attempt timed out in simulated delay", id_));
}

void PgSource::stream(const FetchRequest& r, const std::function<void(const PGresult*)>& on_row) {
  PGconn* c = conn_.get();
  using namespace std::chrono;
  const auto iso = [](Micros t) { return std::format("{:%FT%T}+00", sys_time<microseconds>{microseconds{t}}); };
  const std::string lo = iso(r.lo), hi = iso(r.hi);
  const bool pushed = r.plan != Plan::A;
  if (pushed && !r.id_array) throw Error("plan needs an eligible ID array");
  const Oid types[] = {kText, kText, kTextArray};
  const char* values[] = {lo.c_str(), hi.c_str(), pushed ? r.id_array->data() : nullptr};
  const int lengths[] = {0, 0, pushed ? static_cast<int>(r.id_array->size()) : 0};
  const int formats[] = {0, 0, 1};
  const auto plan = static_cast<size_t>(r.plan);
  if (!PQsendQueryParams(c, kSql[plan], pushed ? 3 : 2, types, values, lengths, formats, 1) || !PQsetSingleRowMode(c))
    throw_pg(c, nullptr, id_);
  while (const int more = PQflush(c)) {
    if (more < 0) throw_pg(c, nullptr, id_);
    wait(r, POLLIN | POLLOUT);
    if (!PQconsumeInput(c)) throw_pg(c, nullptr, id_);
  }
  bool checked = false, complete = false;
  for (int64_t seen = 0;; ++seen) {
    if (seen % 1024 == 0) {  // a steady stream of rows might never reach wait()
      if (r.stop.stop_requested()) throw Cancelled("query cancelled");
      if (Clock::now() >= r.deadline) throw AttemptTimeout(std::format("source {}: attempt timed out", id_));
    }
    while (PQisBusy(c)) {
      wait(r, POLLIN);
      if (!PQconsumeInput(c)) throw_pg(c, nullptr, id_);
    }
    const Result res(PQgetResult(c));
    if (!res) break;
    const auto status = PQresultStatus(res.get());
    if (status != PGRES_SINGLE_TUPLE && status != PGRES_TUPLES_OK) throw_pg(c, res.get(), id_);
    if (!checked) {
      const auto& want = kTypes[plan];
      if (PQnfields(res.get()) != static_cast<int>(want.size())) throw InvalidInput("unexpected source columns");
      for (size_t i = 0; i < want.size(); ++i)
        if (PQftype(res.get(), static_cast<int>(i)) != want[i]) throw InvalidInput("unexpected source column type");
      checked = true;
    }
    if (status == PGRES_TUPLES_OK) complete = true;  // the final empty result marks a complete stream
    else on_row(res.get());
  }
  if (!complete) throw Retryable(std::format("source {}: stream ended early", id_));
}

}  // namespace fedsql
