// Stream rows from a read-only PostgreSQL source and track bytes and deadlines.
#pragma once
#include <libpq-fe.h>
#include <functional>
#include <memory>
#include <stop_token>
#include "catalog/catalog.hpp"

namespace fedsql {

// Both databases run locally. Simulate link delay after the real transfer.
struct SimDelay { double request_ms = 0, ms_per_mib = 0; };
// The low profile models 0.5 ms and 200 MiB/s. The high profile models 20 ms and 10 MiB/s.
SimDelay sim_profile(const std::string& name);

struct FetchStats {  // accumulates across attempts, including failed ones
  int64_t request_bytes = 0, response_bytes = 0;
  double source_ms = 0;  // send to last row consumed, staging included
  double link_ms = 0;    // time actually spent waiting out the simulated delay
};

// Eligible IDs encoded once as a binary text[] parameter.
std::string encode_text_array(const std::vector<std::string>& ids);

struct FetchRequest {
  Plan plan;
  Micros lo, hi;
  const std::string* id_array = nullptr;  // required for B and C
  SimDelay sim;
  std::stop_token stop;
  Clock::time_point deadline;
};

class PgSource {
 public:
  PgSource(std::string conninfo, int source_id) : conninfo_(std::move(conninfo)), id_(source_id) {}
  // Connect if needed, check the server version and match the dataset to the manifest.
  void ensure_connected(const Manifest& m);
  // Pass each row to on_row. If streaming fails, try to cancel the query, disconnect and throw.
  void fetch(const FetchRequest& r, FetchStats& stats, const std::function<void(const PGresult*)>& on_row);
  void disconnect() { conn_.reset(); }
 private:
  void stream(const FetchRequest& r, const std::function<void(const PGresult*)>& on_row);
  void wait(const FetchRequest& r, short events) const;
  void cancel_running() const;
  std::string conninfo_;
  int id_;
  std::unique_ptr<PGconn, void (*)(PGconn*)> conn_{nullptr, PQfinish};
};

std::string_view pg_text(const PGresult* r, int col);
int64_t pg_int64(const PGresult* r, int col);

// Bytes that crossed the socket for a descriptor since process start (see net_meter.cpp).
struct NetBytes { int64_t sent, received; };
NetBytes net_bytes(int fd);

}  // namespace fedsql
