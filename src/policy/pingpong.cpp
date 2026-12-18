// Placement-neutral migration load, for measuring what migrations cost the application.
//   odd epochs:  promote `rate` random slow pages and demote `rate` random fast pages
//   even epochs: move the same pages back (only those whose move succeeded)
// Placement returns to first-touch every two epochs, and at most `rate` pages per tier are ever
// displaced (rate << fast tier), so throughput differences against `none` are the migration
// cost itself (page copies, TLB shootdowns, threads stalled on pages in flight), not placement.
// Parameters: rate=4096 (pages per direction per epoch; capped by the budget) seed=1
//   hot=0|1 (1: pick only pages sampled within the last hot_age epochs, i.e. pages in active
//   use, to measure what a move costs when threads are touching the page) hot_age=4
#include <algorithm>

#include "policy/policies.h"

namespace tierd {
namespace {

class PingPongPolicy : public Policy {
 public:
  void configure(const Params& p) override {
    rate_ = size_t(p.integer("rate", int64_t(rate_)));
    rng_ = uint64_t(p.integer("seed", 1)) * 0x9E3779B97F4A7C15ull + 1;
    hot_ = p.integer("hot", 0) != 0;
    hot_age_ = uint32_t(p.integer("hot_age", int64_t(hot_age_)));
  }

  void decide(const EpochCtx& c, Decision& out) override {
    out.clear();
    const PageTable& t = *c.table;
    const size_t n = t.size();
    if (n == 0 || rate_ == 0) return;
    if (back_) {
      // Return last epoch's pages to their original tier.
      for (PageIdx i : went_fast_)
        if (i < n && t.tier_of(i) == Tier::Fast) out.demote.push_back(i);
      for (PageIdx i : went_slow_)
        if (i < n && t.tier_of(i) == Tier::Slow) out.promote.push_back(i);
      went_fast_.clear();
      went_slow_.clear();
      back_ = false;
      return;
    }
    const size_t want = std::min({rate_, size_t(c.max_promote), size_t(c.max_demote)});
    const size_t max_tries = (hot_ ? 200 : 20) * want;
    // Hot mode draws from a small set, so skip repeats while drawing (random mode keeps the
    // simpler draw-then-dedup behaviour).
    if (hot_) picked_.assign(n, 0);
    for (size_t tries = 0; tries < max_tries && (out.promote.size() < want || out.demote.size() < want);
         ++tries) {
      PageIdx i = PageIdx(next() % n);
      if (hot_) {
        if (picked_[i] || t.age(i, c.epoch) > hot_age_) continue;  // never sampled = UINT32_MAX
        picked_[i] = 1;
      }
      Tier tr = t.tier_of(i);
      if (tr == Tier::Slow && out.promote.size() < want) out.promote.push_back(i);
      else if (tr == Tier::Fast && out.demote.size() < want) out.demote.push_back(i);
    }
    dedup(out.promote);
    dedup(out.demote);
    // Keep the pair counts equal so occupancy is unchanged.
    size_t m = std::min(out.promote.size(), out.demote.size());
    out.promote.resize(m);
    out.demote.resize(m);
    went_fast_ = out.promote;
    went_slow_ = out.demote;
    back_ = true;
  }

  const char* name() const override { return "pingpong"; }

 private:
  static void dedup(std::vector<PageIdx>& v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
  }
  uint64_t next() {  // splitmix64
    uint64_t z = (rng_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }

  size_t rate_ = 4096;
  uint64_t rng_ = 0x9E3779B97F4A7C16ull;
  bool back_ = false;
  bool hot_ = false;
  uint32_t hot_age_ = 4;
  std::vector<PageIdx> went_fast_, went_slow_;
  std::vector<uint8_t> picked_;
};

}  // namespace

std::unique_ptr<Policy> make_pingpong_policy() { return std::make_unique<PingPongPolicy>(); }

}  // namespace tierd
