// Virtual tiers: pages get a label, nothing is moved. Works on a single-NUMA machine and in replay.
// New pages are placed "first-seen": fast while capacity remains, else slow.
#pragma once

#include "actuator/actuator.h"

namespace tierd {

class ShadowActuator : public Actuator, public Placer {
 public:
  explicit ShadowActuator(uint64_t fast_cap_pages) : cap_(fast_cap_pages) {}

  bool attach(PageTable& table, std::string* err) override;
  MigrateResult migrate(PageTable& table, const std::vector<PageIdx>& pages, Tier dst) override;
  const char* name() const override { return "shadow"; }

  Tier place_new(PageIdx idx) override;

 private:
  uint64_t cap_;
  PageTable* table_ = nullptr;
};

}  // namespace tierd
