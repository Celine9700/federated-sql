#include "catalog/duck.hpp"

namespace fedsql {

void throw_duck(duckdb_error_type type, const std::string& message) {
  const std::string first = message.substr(0, message.find('\n'));
  if (type == DUCKDB_ERROR_OUT_OF_MEMORY)
    throw ResourceLimit("local engine hit the memory cap: " + first);
  throw Error("duckdb: " + first);
}

DuckDb::DuckDb() : db_(nullptr, [](duckdb_database d) { duckdb_close(&d); }) {
  duckdb_database d = nullptr;
  if (duckdb_open(nullptr, &d) != DuckDBSuccess) throw Error("cannot open duckdb");
  db_.reset(d);
  const DuckConn c(*this);
  // Disable disk spills and extension downloads. Plans must fit in memory.
  for (const char* s : {"SET threads=2", "SET temp_directory=''",
                        "SET autoinstall_known_extensions=false", "SET autoload_known_extensions=false",
                        "SET preserve_insertion_order=false"})
    c.exec(s);
}

DuckConn::DuckConn(const DuckDb& db) : conn_(nullptr, [](duckdb_connection c) { duckdb_disconnect(&c); }) {
  duckdb_connection c = nullptr;
  if (duckdb_connect(db.get(), &c) != DuckDBSuccess) throw Error("cannot connect to duckdb");
  conn_.reset(c);
}

DuckConn::Prepared DuckConn::prepare(const std::string& sql) const {
  duckdb_prepared_statement s = nullptr;
  const auto state = duckdb_prepare(get(), sql.c_str(), &s);
  Prepared p(s, [](duckdb_prepared_statement x) { duckdb_destroy_prepare(&x); });
  if (state != DuckDBSuccess) throw Error(std::string("duckdb: ") + duckdb_prepare_error(s));
  return p;
}

void DuckConn::exec(const std::string& sql, std::span<const std::string> params,
                    const std::function<void(duckdb_data_chunk)>& on_chunk) const {
  Prepared once(nullptr, nullptr);
  const Prepared* stmt = &once;
  if (sql.starts_with("SET ")) {
    once = prepare(sql);  // caching SET would add a new entry for every distinct value
  } else {
    auto it = prepared_.find(sql);
    if (it == prepared_.end()) it = prepared_.emplace(sql, prepare(sql)).first;
    stmt = &it->second;
  }
  for (idx_t i = 0; i < params.size(); ++i)
    if (duckdb_bind_varchar_length(stmt->get(), i + 1, params[i].data(), params[i].size()) != DuckDBSuccess)
      throw Error("duckdb: cannot bind parameter in " + sql);
  struct Res {
    duckdb_result r{};
    ~Res() { duckdb_destroy_result(&r); }
  } res;
  if (duckdb_execute_prepared(stmt->get(), &res.r) != DuckDBSuccess)
    throw_duck(duckdb_result_error_type(&res.r), duckdb_result_error(&res.r));
  while (duckdb_data_chunk ch = duckdb_fetch_chunk(res.r)) {
    const std::unique_ptr<_duckdb_data_chunk, void (*)(duckdb_data_chunk)> guard(
        ch, [](duckdb_data_chunk c) { duckdb_destroy_data_chunk(&c); });
    if (on_chunk) on_chunk(ch);
  }
  if (const char* e = duckdb_result_error(&res.r); e && *e)
    throw_duck(duckdb_result_error_type(&res.r), e);
}

std::string_view duck_text(duckdb_vector v, idx_t row) {
  auto* s = static_cast<duckdb_string_t*>(duckdb_vector_get_data(v)) + row;
  return {duckdb_string_t_data(s), duckdb_string_t_length(*s)};
}

std::vector<std::vector<std::string>> DuckConn::rows(const std::string& sql,
                                                     std::span<const std::string> params) const {
  std::vector<std::vector<std::string>> out;
  exec(sql, params, [&](duckdb_data_chunk ch) {
    const idx_t n = duckdb_data_chunk_get_size(ch), cols = duckdb_data_chunk_get_column_count(ch);
    for (idx_t r = 0; r < n; ++r) {
      auto& row = out.emplace_back();
      for (idx_t c = 0; c < cols; ++c) {
        const auto v = duckdb_data_chunk_get_vector(ch, c);
        auto type = duckdb_vector_get_column_type(v);
        const bool text = duckdb_get_type_id(type) == DUCKDB_TYPE_VARCHAR;
        duckdb_destroy_logical_type(&type);
        if (!text) throw Error("rows() expects VARCHAR columns: " + sql);
        uint64_t* valid = duckdb_vector_get_validity(v);
        row.emplace_back(!valid || duckdb_validity_row_is_valid(valid, r) ? duck_text(v, r) : "");
      }
    }
  });
  return out;
}

}  // namespace fedsql
