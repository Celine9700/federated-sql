// Check the dataset manifest and Parquet catalog before running a query.
#pragma once
#include "catalog/duck.hpp"
#include "core/kv.hpp"

namespace fedsql {

inline constexpr int kSchemaVersion = 1;
inline constexpr std::string_view kDuckDbVersion = "v2.0.1";

std::string sha256_file(const std::string& path);

struct Manifest {
  std::string dir, name, currency, sha256;  // sha256 of the manifest file itself
  Micros start = 0, end = 0;
  std::array<int64_t, kSources> rows{};
  std::string catalog_path() const { return dir + "/catalog.parquet"; }
};

// Check DIR/manifest against the schema, DuckDB version and catalog checksum.
Manifest load_manifest(const std::string& dir);

// Loads the Parquet catalog into table `catalog`. Rejects null or duplicate instrument IDs.
void load_catalog(const DuckConn& c, const std::string& parquet_path);
std::vector<std::string> eligible_instruments(const DuckConn& c, const std::string& category);

}  // namespace fedsql
