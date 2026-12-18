// Real migration with move_pages(2) between two NUMA nodes (raw syscall, no libnuma).
#pragma once

#include <sys/types.h>

#include "actuator/actuator.h"

namespace tierd {

struct NumaCfg {
  pid_t pid = 0;
  int fast_node = 0;
  int slow_node = 1;
  unsigned migrators = 4;  // worker threads per migrate() call
  size_t batch = 4096;     // pages per move_pages call
};

class NumaActuator : public Actuator {
 public:
  explicit NumaActuator(const NumaCfg& cfg) : cfg_(cfg) {}

  bool attach(PageTable& table, std::string* err) override;
  void sync_new(PageTable& table) override;
  MigrateResult migrate(PageTable& table, const std::vector<PageIdx>& pages, Tier dst) override;
  const char* name() const override { return "numa"; }

  int last_errno() const { return last_errno_; }

 private:
  // Queries the node of every tracked page (or only batches containing Unknown pages)
  // with move_pages(nodes=NULL) and sets table tiers.
  void query_all(PageTable& table, bool only_unknown);
  Tier tier_from_node(int node) const;

  NumaCfg cfg_;
  int last_errno_ = 0;
};

}  // namespace tierd
