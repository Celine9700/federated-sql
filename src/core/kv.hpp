// Read key=value files for the dataset manifest and the saved cost model.
#pragma once
#include <fstream>
#include <iterator>
#include "core/types.hpp"

namespace fedsql {

inline std::string read_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw InvalidInput("cannot read " + path);
  return {std::istreambuf_iterator<char>(in), {}};
}

inline std::vector<std::string> split(std::string_view s, char sep) {
  std::vector<std::string> out;
  for (size_t at = 0;;) {
    const auto p = s.find(sep, at);
    out.emplace_back(s.substr(at, p - at));
    if (p == s.npos) return out;
    at = p + 1;
  }
}

struct KeyValues {
  std::map<std::string, std::string> kv;

  static KeyValues load(const std::string& path) {
    KeyValues out;
    for (const auto& line : split(read_file(path), '\n')) {
      if (line.empty() || line[0] == '#') continue;
      const auto eq = line.find('=');
      if (eq == line.npos) throw InvalidInput(path + ": expected key=value: " + line);
      if (!out.kv.emplace(line.substr(0, eq), line.substr(eq + 1)).second)
        throw InvalidInput(path + ": repeated key " + line.substr(0, eq));
    }
    return out;
  }
  const std::string& at(const std::string& k) const {
    const auto it = kv.find(k);
    if (it == kv.end()) throw InvalidInput("missing key " + k);
    return it->second;
  }
};

}  // namespace fedsql
