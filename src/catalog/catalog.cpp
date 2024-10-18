#include "catalog/catalog.hpp"

namespace fedsql {

std::string sha256_file(const std::string& path) {
  // Keep this instance local. With a static one, we sometimes saw heap corruption at shutdown.
  const DuckDb db;
  const std::vector<std::string> p{path};
  const auto r = DuckConn(db).rows("SELECT sha256(content) FROM read_blob($1)", p);
  if (r.size() != 1) throw InvalidInput("cannot hash " + path);
  return r[0][0];
}

Manifest load_manifest(const std::string& dir) {
  const std::string path = dir + "/manifest";
  const auto kv = KeyValues::load(path);
  if (parse_int<int>(kv.at("schema_version")) != kSchemaVersion)
    throw InvalidInput("manifest schema_version mismatch: " + kv.at("schema_version"));
  if (kv.at("duckdb_version") != kDuckDbVersion || duckdb_library_version() != kDuckDbVersion)
    throw InvalidInput("duckdb version mismatch: manifest " + kv.at("duckdb_version") + ", library " +
                       duckdb_library_version() + ", pinned " + std::string(kDuckDbVersion));
  Manifest m{.dir = dir, .name = kv.at("name"), .currency = kv.at("currency"),
             .sha256 = sha256_file(path), .start = parse_utc(kv.at("start_utc")),
             .end = parse_utc(kv.at("end_utc")),
             .rows = {parse_int<int64_t>(kv.at("rows0")), parse_int<int64_t>(kv.at("rows1"))}};
  if (sha256_file(m.catalog_path()) != kv.at("sha256_catalog_parquet"))
    throw InvalidInput("catalog checksum mismatch in " + dir);
  return m;
}

void load_catalog(const DuckConn& c, const std::string& parquet_path) {
  const std::vector<std::string> p{parquet_path};
  c.exec("CREATE OR REPLACE TABLE catalog AS SELECT instrument_id::VARCHAR AS instrument_id, "
         "category::VARCHAR AS category FROM read_parquet($1)", p);
  if (!c.rows("SELECT 'x' FROM catalog WHERE instrument_id IS NULL OR category IS NULL LIMIT 1").empty())
    throw InvalidInput("catalog has a null instrument_id or category");
  // A duplicate ID would count the same trade twice when we join the catalog.
  const auto dup = c.rows("SELECT instrument_id FROM catalog GROUP BY 1 HAVING count(*) > 1 ORDER BY 1 LIMIT 1");
  if (!dup.empty()) throw InvalidInput("duplicate catalog instrument_id: " + dup[0][0]);
}

std::vector<std::string> eligible_instruments(const DuckConn& c, const std::string& category) {
  const std::vector<std::string> p{category};
  std::vector<std::string> ids;
  c.exec("SELECT instrument_id FROM catalog WHERE category = $1 ORDER BY 1", p, [&](duckdb_data_chunk ch) {
    const auto v = duckdb_data_chunk_get_vector(ch, 0);
    for (idx_t r = 0; r < duckdb_data_chunk_get_size(ch); ++r) ids.emplace_back(duck_text(v, r));
  });
  return ids;
}

}  // namespace fedsql
