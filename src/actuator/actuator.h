// Actuator interface: how pages are moved. See docs/architecture.md section 7.
#pragma once

#include <string>
#include <vector>

#include "common/types.h"
#include "state/page_table.h"

namespace tierd {

struct MigrateResult {
  uint32_t moved = 0;
  uint32_t failed = 0;
  double ns_per_page = 0.0;  // wall time / pages attempted (0 if none attempted)
};

class Actuator {
 public:
  virtual ~Actuator() = default;
  // Fills initial tiers in `table`.
  virtual bool attach(PageTable& table, std::string* err) = 0;
  // Resolves the tier of pages still Unknown (after PageTable::rebuild).
  virtual void sync_new(PageTable& table) { (void)table; }
  // Moves `pages` to `dst` and updates tier + last_mig in `table` for pages that moved.
  virtual MigrateResult migrate(PageTable& table, const std::vector<PageIdx>& pages, Tier dst) = 0;
  virtual const char* name() const = 0;
};

}  // namespace tierd
