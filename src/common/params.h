// Tiny key=value parameter bag used for policy parameters (--param k=v).
#pragma once

#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>

namespace tierd {

class Params {
 public:
  void set(const std::string& k, const std::string& v) { kv_[k] = v; }

  // Parses "key=value"; returns false if there is no '='.
  bool parse(const std::string& kv) {
    size_t eq = kv.find('=');
    if (eq == std::string::npos || eq == 0) return false;
    kv_[kv.substr(0, eq)] = kv.substr(eq + 1);
    return true;
  }

  bool has(const std::string& k) const { return kv_.count(k) != 0; }

  std::string str(const std::string& k, const std::string& def) const {
    auto it = kv_.find(k);
    return it == kv_.end() ? def : it->second;
  }

  double num(const std::string& k, double def) const {
    auto it = kv_.find(k);
    if (it == kv_.end()) return def;
    char* end = nullptr;
    double v = std::strtod(it->second.c_str(), &end);
    return (end == it->second.c_str()) ? def : v;
  }

  int64_t integer(const std::string& k, int64_t def) const {
    auto it = kv_.find(k);
    if (it == kv_.end()) return def;
    char* end = nullptr;
    long long v = std::strtoll(it->second.c_str(), &end, 0);
    return (end == it->second.c_str()) ? def : static_cast<int64_t>(v);
  }

  bool flag(const std::string& k, bool def) const {
    auto it = kv_.find(k);
    if (it == kv_.end()) return def;
    const std::string& s = it->second;
    return !(s == "0" || s == "false" || s == "no" || s == "off");
  }

  const std::map<std::string, std::string>& all() const { return kv_; }

 private:
  std::map<std::string, std::string> kv_;
};

}  // namespace tierd
