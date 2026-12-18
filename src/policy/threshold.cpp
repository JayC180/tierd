// HeMem-like: fixed hotness thresholds on the shared score.
//   promote  slow pages touched this epoch with score >= hot
//   demote   fast pages with score < cold, only as needed to make room
// Parameters: hot=2.0 cold=0.25 min_residency=2 scan_limit=4194304
#include <algorithm>

#include "policy/policies.h"
#include "policy/policy_util.h"

namespace tierd {
namespace {

class ThresholdPolicy : public Policy {
 public:
  void configure(const Params& p) override {
    guard_.configure(p);
    hot_ = float(p.num("hot", hot_));
    cold_ = float(p.num("cold", cold_));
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

    cands_.clear();
    for (PageIdx i : t.touched()) {
      if (t.tier_of(i) != Tier::Slow) continue;
      if (t.since_migration(i, e) < min_res_) continue;
      float s = t.score(i, e);
      if (s >= hot_) cands_.emplace_back(-s, i);  // ascending sort = hottest first
    }
    std::sort(cands_.begin(), cands_.end());

    size_t np = std::min<size_t>(cands_.size(), c.max_promote);
    if (np == 0) return;
    size_t free_pages =
        c.fast_cap_pages > c.fast_used_pages ? size_t(c.fast_cap_pages - c.fast_used_pages) : 0;
    size_t need = np > free_pages ? np - free_pages : 0;
    need = std::min<size_t>(need, c.max_demote);

    if (need > 0) {
      find_cold_fast(
          t, need, scan_limit_, &hand_,
          [&](PageIdx i) {
            return t.since_migration(i, e) < min_res_ ? 1e9f : t.score(i, e);
          },
          kZeroScore, &victims_);
      for (const auto& kv : victims_) {
        if (kv.first >= cold_) break;  // sorted ascending: the rest are warmer
        out.demote.push_back(kv.second);
      }
    }
    np = std::min(np, free_pages + out.demote.size());
    for (size_t k = 0; k < np; ++k) out.promote.push_back(cands_[k].second);
  }

  const char* name() const override { return "threshold"; }
  std::string metrics_json() const override { return guard_.json(); }

 private:
  ThrashGuard guard_;
  float hot_ = 2.0f, cold_ = 0.25f;
  uint32_t min_res_ = 2;
  size_t scan_limit_ = size_t(1) << 22;
  PageIdx hand_ = 0;
  std::vector<std::pair<float, PageIdx>> cands_, victims_;
};

}  // namespace

std::unique_ptr<Policy> make_threshold_policy() { return std::make_unique<ThresholdPolicy>(); }

}  // namespace tierd
