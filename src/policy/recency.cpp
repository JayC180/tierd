// LRU / TPP-"active list"-like recency rule using the 8-epoch touch history.
//   promote  slow pages touched this epoch and in >= min_touches of the last `window` epochs
//   demote   fast pages untouched for >= `window` epochs, oldest first, only as needed
// Parameters: window=4 (1..8) min_touches=2 min_residency=2 scan_limit=4194304
#include <algorithm>

#include "policy/policies.h"
#include "policy/policy_util.h"

namespace tierd {
namespace {

class RecencyPolicy : public Policy {
 public:
  void configure(const Params& p) override {
    guard_.configure(p);
    window_ = unsigned(std::min<int64_t>(8, std::max<int64_t>(1, p.integer("window", window_))));
    min_touches_ = int(p.integer("min_touches", min_touches_));
    min_res_ = uint32_t(p.integer("min_residency", min_res_));
    scan_limit_ = size_t(p.integer("scan_limit", int64_t(scan_limit_)));
  }

  void decide(const EpochCtx& c, Decision& out) override {
    out.clear();
    if (!guard_.allow(c)) return;
    decide_impl(c, out);
    guard_.record(c.epoch, out.promote, out.demote);
  }

  void decide_impl(const EpochCtx& c, Decision& out) {
    out.clear();
    const PageTable& t = *c.table;
    const uint32_t e = c.epoch;
    const uint8_t mask = uint8_t((1u << window_) - 1u);

    cands_.clear();
    for (PageIdx i : t.touched()) {
      if (t.tier_of(i) != Tier::Slow) continue;
      if (t.since_migration(i, e) < min_res_) continue;
      int touches = popcount8(uint8_t(t.hist_at(i, e) & mask));
      if (touches < min_touches_) continue;
      // More recent touches first, ties by score.
      cands_.emplace_back(-(float(touches) * 1e6f) - t.score(i, e), i);
    }
    std::sort(cands_.begin(), cands_.end());

    size_t np = std::min<size_t>(cands_.size(), c.max_promote);
    if (np == 0) return;
    size_t free_pages =
        c.fast_cap_pages > c.fast_used_pages ? size_t(c.fast_cap_pages - c.fast_used_pages) : 0;
    size_t need = np > free_pages ? np - free_pages : 0;
    need = std::min<size_t>(need, c.max_demote);

    if (need > 0) {
      const float idle_key = -float(window_);
      find_cold_fast(
          t, need, scan_limit_, &hand_,
          [&](PageIdx i) {
            if (t.since_migration(i, e) < min_res_) return 1e9f;
            uint32_t a = t.age(i, e);
            return -float(std::min<uint32_t>(a, 1000000u));  // older = colder
          },
          idle_key, &victims_);
      for (const auto& kv : victims_) {
        if (kv.first > idle_key) break;  // not idle for a full window yet
        out.demote.push_back(kv.second);
      }
    }
    np = std::min(np, free_pages + out.demote.size());
    for (size_t k = 0; k < np; ++k) out.promote.push_back(cands_[k].second);
  }

  const char* name() const override { return "recency"; }
  std::string metrics_json() const override { return guard_.json(); }

 private:
  ThrashGuard guard_;
  unsigned window_ = 4;
  int min_touches_ = 2;
  uint32_t min_res_ = 2;
  size_t scan_limit_ = size_t(1) << 22;
  PageIdx hand_ = 0;
  std::vector<std::pair<float, PageIdx>> cands_, victims_;
};

}  // namespace

std::unique_ptr<Policy> make_recency_policy() { return std::make_unique<RecencyPolicy>(); }

}  // namespace tierd
