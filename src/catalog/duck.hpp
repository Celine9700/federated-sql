// Use RAII to close DuckDB handles when they go out of scope.
#pragma once
#include <duckdb.h>
#include <functional>
#include <memory>
#include <span>
#include "core/types.hpp"

namespace fedsql {

[[noreturn]] void throw_duck(duckdb_error_type type, const std::string& message);

class DuckDb {
 public:
  DuckDb();
  duckdb_database get() const { return db_.get(); }
 private:
  std::unique_ptr<_duckdb_database, void (*)(duckdb_database)> db_;
};

class DuckConn {
 public:
  explicit DuckConn(const DuckDb& db);
  // Bind text parameters and call on_chunk for each result chunk. Only one thread
  // can use a connection at a time. Cache prepared queries on that connection
  // because parsing the same SQL every interval costs several milliseconds.
  void exec(const std::string& sql, std::span<const std::string> params = {},
            const std::function<void(duckdb_data_chunk)>& on_chunk = {}) const;
  std::vector<std::vector<std::string>> rows(const std::string& sql,
                                             std::span<const std::string> params = {}) const;
  duckdb_connection get() const { return conn_.get(); }
 private:
  using Prepared = std::unique_ptr<_duckdb_prepared_statement, void (*)(duckdb_prepared_statement)>;
  Prepared prepare(const std::string& sql) const;
  std::unique_ptr<_duckdb_connection, void (*)(duckdb_connection)> conn_;
  mutable std::map<std::string, Prepared> prepared_;  // destroyed before conn_
};

std::string_view duck_text(duckdb_vector v, idx_t row);  // caller checks validity

}  // namespace fedsql
