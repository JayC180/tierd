#include "actuator/shadow_actuator.h"

namespace tierd {

bool ShadowActuator::attach(PageTable& table, std::string* err) {
  (void)err;
  table_ = &table;
  table.set_placer(this);  // tiers are assigned lazily, when a page is first sampled
  return true;
}

Tier ShadowActuator::place_new(PageIdx) {
  return table_->count(Tier::Fast) < cap_ ? Tier::Fast : Tier::Slow;
}

MigrateResult ShadowActuator::migrate(PageTable& table, const std::vector<PageIdx>& pages,
                                      Tier dst) {
  MigrateResult res;
  for (PageIdx i : pages) {
    Tier cur = table.tier_of(i);
    if (cur == dst) continue;
    if (dst == Tier::Fast && table.count(Tier::Fast) >= cap_) {
      ++res.failed;
      continue;
    }
    table.set_tier(i, dst);
    table.mark_migrated(i);
    ++res.moved;
  }
  return res;
}

}  // namespace tierd
