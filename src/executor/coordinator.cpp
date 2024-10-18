#include "executor/coordinator.hpp"
#include <cstring>
#include <format>
#include <future>

namespace fedsql {

bool Merger::complete(int source, int interval, const std::vector<Partial>& parts) {
  if (source < 0 || source >= kSources || interval < 0 || interval >= intervals_)
    throw InvalidInput("partition outside the query");
  if (done_.contains({source, interval})) return false;
  auto next = totals_;  // merge into a copy in case a later row fails validation
  for (const auto& p : parts) {
    if (p.source != source || p.interval != interval) throw InvalidInput("partial from another partition");
    if (p.venue.empty() || p.totals.value <= 0 || p.totals.fee <= 0 || p.totals.rows <= 0)
      throw InvalidInput("partial totals must be positive");
    auto& t = next[p.venue];
    t = {checked_add(t.value, p.totals.value), checked_add(t.fee, p.totals.fee), t.rows + p.totals.rows};
  }
  totals_ = std::move(next);
  done_.insert({source, interval});
  return true;
}

std::vector<Ranked> Merger::finish() const {
  if (done_.size() != static_cast<size_t>(intervals_) * kSources) throw Error("incomplete query: ranking withheld");
  return rank_venues(totals_);
}

Policy fixed_policy(Combo c) {
  return [c](int, const IntervalObservation*) { return c; };
}

Policy planned_policy(Planner planner, int intervals, bool switching, std::function<void(const Decision&)> log) {
  return [=, current = Combo{}](int interval, const IntervalObservation* seen) mutable {
    if (interval > 0 && !switching) return current;
    const auto d = seen ? planner.at_boundary(interval, intervals, current, *seen) : planner.initial(intervals);
    if (log) log(d);
    return current = d.chosen;
  };
}

namespace {

// Streams validated rows into a DuckDB staging table in vector-sized chunks.
class StageWriter {
 public:
  StageWriter(const DuckConn& c, const std::string& table, bool with_instrument) : instrument_(with_instrument) {
    c.exec(std::format("CREATE OR REPLACE TABLE {} (venue VARCHAR, {} value_cents BIGINT, fee_cents BIGINT)", table,
                       with_instrument ? "instrument_id VARCHAR," : ""));
    if (duckdb_appender_create(c.get(), nullptr, table.c_str(), &app_) != DuckDBSuccess) check(DuckDBError);
    std::vector<duckdb_logical_type> t;
    for (const auto type : {DUCKDB_TYPE_VARCHAR, DUCKDB_TYPE_VARCHAR, DUCKDB_TYPE_BIGINT, DUCKDB_TYPE_BIGINT})
      t.push_back(duckdb_create_logical_type(type));
    const size_t skip = with_instrument ? 0 : 1;
    chunk_ = duckdb_create_data_chunk(t.data() + skip, t.size() - skip);
    for (auto& x : t) duckdb_destroy_logical_type(&x);
    bind();
  }
  ~StageWriter() {
    duckdb_destroy_data_chunk(&chunk_);
    duckdb_appender_destroy(&app_);
  }
  StageWriter(const StageWriter&) = delete;
  StageWriter& operator=(const StageWriter&) = delete;

  void add(const PGresult* r) {
    const int v = instrument_ ? 2 : 1;
    const auto venue = pg_text(r, 0);
    const int64_t value = pg_int64(r, v), fee = pg_int64(r, v + 1);
    if (venue.empty() || value <= 0 || fee <= 0) throw InvalidInput("source returned a nonpositive amount or empty venue");
    duckdb_vector_assign_string_element_len(venue_, n_, venue.data(), venue.size());
    if (instrument_) {
      if (PQgetisnull(r, 0, 1)) duckdb_validity_set_row_invalid(valid_, n_);
      else {
        const auto id = pg_text(r, 1);
        duckdb_vector_assign_string_element_len(id_, n_, id.data(), id.size());
      }
    }
    values_[n_] = value;
    fees_[n_] = fee;
    ++rows_;
    if (++n_ == duckdb_vector_size()) flush_chunk();
  }
  int64_t finish() {
    if (n_) flush_chunk();
    check(duckdb_appender_close(app_));
    return rows_;
  }

 private:
  void bind() {
    const idx_t v = instrument_ ? 2 : 1;
    venue_ = duckdb_data_chunk_get_vector(chunk_, 0);
    if (instrument_) {
      id_ = duckdb_data_chunk_get_vector(chunk_, 1);
      duckdb_vector_ensure_validity_writable(id_);
      valid_ = duckdb_vector_get_validity(id_);
    }
    values_ = static_cast<int64_t*>(duckdb_vector_get_data(duckdb_data_chunk_get_vector(chunk_, v)));
    fees_ = static_cast<int64_t*>(duckdb_vector_get_data(duckdb_data_chunk_get_vector(chunk_, v + 1)));
  }
  void flush_chunk() {
    duckdb_data_chunk_set_size(chunk_, n_);
    check(duckdb_append_data_chunk(app_, chunk_));
    if (++chunks_ % 8 == 0) check(duckdb_appender_flush(app_));  // keep buffered rows under the engine's cap
    duckdb_data_chunk_reset(chunk_);
    bind();
    n_ = 0;
  }
  void check(duckdb_state s) const {
    if (s == DuckDBSuccess) return;
    auto e = duckdb_appender_error_data(app_);
    const auto type = duckdb_error_data_error_type(e);
    const char* m = duckdb_error_data_message(e);
    const std::string message = m ? m : "appender failed";
    duckdb_destroy_error_data(&e);
    throw_duck(type, message);
  }

  bool instrument_;
  duckdb_appender app_ = nullptr;
  duckdb_data_chunk chunk_ = nullptr;
  duckdb_vector venue_ = nullptr, id_ = nullptr;
  uint64_t* valid_ = nullptr;
  int64_t *values_ = nullptr, *fees_ = nullptr, rows_ = 0;
  idx_t n_ = 0, chunks_ = 0;
};

PgSource make_source(const std::string& dir, const std::string& db, int s) {
  for (char c : dir + db)
    if (c == '\'' || c == '\\' || c == ' ') throw InvalidInput("unsupported character in connection settings");
  return {std::format("host={0}/{1} user=reader_{1} dbname={2} passfile={0}/reader.pgpass", dir, s, db), s};
}

std::string stage_table(int source) { return "stage_" + std::to_string(source); }

}  // namespace

Coordinator::Coordinator(Manifest m, const std::string& pg_dir, const std::string& database)
    : manifest_(std::move(m)), local_(db_), stage_{DuckConn(db_), DuckConn(db_)},
      sources_{make_source(pg_dir, database, 0), make_source(pg_dir, database, 1)} {
  load_catalog(local_, manifest_.catalog_path());
  for (auto& s : sources_) s.ensure_connected(manifest_);
}

int64_t Coordinator::eligible_count(const std::string& category) const {
  const std::vector<std::string> p{category};
  return parse_int<int64_t>(local_.rows("SELECT count(*)::VARCHAR FROM catalog WHERE category = $1", p).at(0).at(0));
}

int64_t Coordinator::engine_bytes() const {
  return parse_int<int64_t>(local_.rows("SELECT coalesce(sum(memory_usage_bytes), 0)::BIGINT::VARCHAR FROM duckdb_memory()").at(0).at(0));
}

Coordinator::Partition Coordinator::fetch_partition(const Query& q, int source, int interval, Plan plan,
                                                    const std::string& ids, const RunOptions& opt, std::stop_token stop) {
  const auto s = static_cast<size_t>(source);
  Partition p;
  p.trace.source = source;
  p.trace.interval = interval;
  p.trace.plan = plan;
  for (int attempt = 1;; ++attempt) {
    p.trace.attempts = attempt;
    p.partials.clear();  // discard any rows left by the previous attempt
    try {
      const auto deadline = Clock::now() + std::chrono::milliseconds(q.attempt_timeout_ms);
      sources_[s].ensure_connected(manifest_);
      const FetchRequest r{.plan = plan, .lo = q.boundary(interval), .hi = q.boundary(interval + 1), .id_array = &ids,
                           .sim = opt.sim(source, interval, attempt), .stop = stop, .deadline = deadline};
      if (plan == Plan::C) {
        sources_[s].fetch(r, p.trace.fetch, [&](const PGresult* row) {
          p.partials.push_back({source, interval, std::string(pg_text(row, 0)),
                                {parse_positive128(pg_text(row, 1)), parse_positive128(pg_text(row, 2)), pg_int64(row, 3)}});
        });
        p.trace.returned = static_cast<int64_t>(p.partials.size());
      } else {
        StageWriter w(stage_[s], stage_table(source), plan == Plan::A);
        sources_[s].fetch(r, p.trace.fetch, [&](const PGresult* row) { w.add(row); });
        const auto t0 = Clock::now();
        p.trace.returned = w.finish();
        p.trace.fetch.source_ms += ms_since(t0);
      }
      return p;
    } catch (const Retryable& e) {
      if (stop.stop_requested()) throw Cancelled("query cancelled");
      if (attempt >= q.max_attempts) throw Error(std::format("{} (interval {}, gave up after {} attempts)", e.what(), interval, attempt));
    }
  }
}

void Coordinator::aggregate_locally(const Query& q, Partition& p) const {
  const auto t0 = Clock::now();
  const auto table = stage_table(p.trace.source);
  if (p.trace.plan != Plan::C) {
    const bool join = p.trace.plan == Plan::A;
    const std::string sql = std::format(
        "SELECT venue, sum(value_cents), sum(fee_cents), count(*) FROM {} {} GROUP BY venue", table,
        join ? "JOIN catalog USING (instrument_id) WHERE category = $1" : "");
    const std::vector<std::string> params(join ? 1 : 0, q.category);
    local_.exec(sql, params, [&](duckdb_data_chunk ch) {
      const auto col = [&](idx_t i) { return duckdb_data_chunk_get_vector(ch, i); };
      const auto big = [&](idx_t i, idx_t r) {  // DuckDB sums BIGINT into a checked HUGEINT
        const auto h = static_cast<duckdb_hugeint*>(duckdb_vector_get_data(col(i)))[r];
        return static_cast<Int128>((static_cast<UInt128>(static_cast<uint64_t>(h.upper)) << 64) | h.lower);
      };
      for (idx_t r = 0; r < duckdb_data_chunk_get_size(ch); ++r)
        p.partials.push_back({p.trace.source, p.trace.interval, std::string(duck_text(col(0), r)),
                              {big(1, r), big(2, r), static_cast<int64_t*>(duckdb_vector_get_data(col(3)))[r]}});
    });
    local_.exec("DROP TABLE " + table);
  }
  for (const auto& x : p.partials) p.trace.matched += x.totals.rows;
  if (p.trace.plan == Plan::A) p.trace.scanned = p.trace.returned;
  p.trace.local_ms = ms_since(t0);
}

QueryResult Coordinator::run(const Query& q, const Policy& policy, const RunOptions& opt) {
  q.validate();
  if (q.currency != manifest_.currency)
    throw InvalidInput("query currency " + q.currency + " does not match dataset currency " + manifest_.currency);
  const auto t0 = Clock::now();
  QueryResult out;
  Merger merger(q.intervals);
  std::string ids;
  int64_t client_bytes = 0;
  const auto cap_engine = [&] {  // give DuckDB the budget left after reserving our buffers
    const int64_t left = q.memory_budget_bytes - client_bytes;
    if (left <= 0) throw ResourceLimit("eligible ID array alone exceeds the memory budget");
    if (left != engine_limit_) local_.exec(std::format("SET memory_limit='{}B'", left));
    engine_limit_ = left;
  };
  cap_engine();
  out.eligible_ids = eligible_count(q.category);
  std::optional<IntervalObservation> seen;
  struct DropStaged {  // clear staged rows even on failure so the next query gets its full budget
    const DuckConn& c;
    ~DropStaged() {
      for (int s = 0; s < kSources; ++s) {
        try {
          c.exec("DROP TABLE IF EXISTS " + stage_table(s));
        } catch (const std::exception&) {
          // Plans A and B replace this table before reading it again.
        }
      }
    }
  };
  const DropStaged cleanup{local_};  // clean up after measuring total_ms

  for (int i = 0; i < q.intervals; ++i) {
    if (opt.stop.stop_requested()) throw Cancelled("query cancelled");
    const auto boundary = Clock::now();
    const Combo combo = policy(i, seen ? &*seen : nullptr);
    out.planning_ms += ms_since(boundary);
    const bool switched = i > 0 && combo != out.combos.back();
    out.combos.push_back(combo);
    const bool pushed = std::ranges::any_of(combo, [](Plan p) { return p != Plan::A; });
    if (pushed && ids.empty()) {
      ids = encode_text_array(eligible_instruments(local_, q.category));
      client_bytes = static_cast<int64_t>(ids.size()) * (1 + kSources);  // one local copy and one send buffer per source
      cap_engine();
    }
    if (switched) {
      ++out.switches;
      out.transition_ms += ms_since(boundary);
    }

    std::array<Partition, kSources> parts;
    std::stop_source group;  // first failure stops the other source
    const std::stop_callback forward(opt.stop, [&] { group.request_stop(); });
    std::array<std::future<Partition>, kSources> work;
    for (int s = 0; s < kSources; ++s) {
      const Plan plan = combo[static_cast<size_t>(s)];
      work[static_cast<size_t>(s)] = std::async(std::launch::async, [&, s, plan]() -> Partition {
        if (plan != Plan::A && out.eligible_ids == 0) {  // skip the request when no IDs match
          Partition p;
          p.trace = {.source = s, .interval = i, .attempts = 0, .plan = plan, .scanned = {}, .fetch = {}};
          if (plan == Plan::B) StageWriter(stage_[static_cast<size_t>(s)], stage_table(s), false).finish();
          return p;
        }
        try {
          return fetch_partition(q, s, i, plan, ids, opt, group.get_token());
        } catch (...) {
          group.request_stop();
          throw;
        }
      });
    }
    std::exception_ptr failure, cancelled;
    for (size_t s = 0; s < kSources; ++s) {
      try {
        parts[s] = work[s].get();
      } catch (const Cancelled&) {
        cancelled = std::current_exception();
      } catch (...) {
        failure = std::current_exception();
      }
    }
    if (failure) std::rethrow_exception(failure);  // report the failure that triggered cancellation
    if (cancelled) std::rethrow_exception(cancelled);

    out.tracked_peak_bytes = std::max(out.tracked_peak_bytes, client_bytes + engine_bytes());
    for (auto& p : parts) aggregate_locally(q, p);
    seen.emplace();
    for (size_t s = 0; s < kSources; ++s) {
      const auto& t = parts[s].trace;
      if (!merger.complete(t.source, t.interval, parts[s].partials)) throw Error("partition completed twice");
      (*seen)[s] = {t.plan, t.scanned, t.matched, t.returned, t.fetch.source_ms + t.fetch.link_ms};
      out.trace.push_back(t);
    }
  }
  if (opt.stop.stop_requested()) throw Cancelled("query cancelled");
  out.ranking = merger.finish();
  out.total_ms = ms_since(t0);
  return out;
}

}  // namespace fedsql
