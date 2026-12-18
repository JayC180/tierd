// ARMS/Memtis-style relative ranking: no absolute hot threshold. Hot slow-tier candidates are
// swapped with the coldest fast-tier pages when clearly better, optionally gated by a
// migration cost-benefit test.
//
//   swap (p, q) if  score_p > (1 + hyst) * score_q + margin
//   and, if cost_gate:  (score_p - score_q) * sample_scale * horizon * delta_ns  >  pair_cost_ns
//   free fast slots are filled first (q = nothing, cost of one page).
//
// Parameters (defaults):
//   min_score=0.5       minimum score for a promotion candidate
//   hyst=0.25 margin=0.25
//   min_residency=2     epochs a page must stay after migrating
//   cost_gate=1         enable cost-benefit gate
//   sample_scale=1      real accesses represented by one sample (runner sets it to the PEBS period)
//   horizon=4           epochs a promoted page is expected to stay hot
//   delta_ns=85         slow-minus-fast access latency (ARMS testbed: 180 - 95 ns)
//   mig_cost_ns=8000    per-page migration cost used until the actuator reports a measurement
//   scan_limit=4194304  fast pages examined per epoch when looking for victims
#include <algorithm>

#include "policy/policies.h"
#include "policy/policy_util.h"

namespace tierd {
namespace {

class TopKPolicy : public Policy {
 public:
  void configure(const Params& p) override {
    guard_.configure(p);
    min_score_ = float(p.num("min_score", min_score_));
    hyst_ = float(p.num("hyst", hyst_));
    margin_ = float(p.num("margin", margin_));
    min_res_ = uint32_t(p.integer("min_residency", min_res_));
    cost_gate_ = p.flag("cost_gate", cost_gate_);
    sample_scale_ = p.num("sample_scale", sample_scale_);
    horizon_ = p.num("horizon", horizon_);
    delta_ns_ = p.num("delta_ns", delta_ns_);
    mig_cost_ns_ = p.num("mig_cost_ns", mig_cost_ns_);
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
      if (s >= min_score_) cands_.emplace_back(-s, i);  // hottest first after sort
    }
    std::sort(cands_.begin(), cands_.end());
    if (cands_.size() > c.max_promote) cands_.resize(c.max_promote);
    if (cands_.empty()) return;

    size_t free_pages =
        c.fast_cap_pages > c.fast_used_pages ? size_t(c.fast_cap_pages - c.fast_used_pages) : 0;
    size_t need = cands_.size() > free_pages ? cands_.size() - free_pages : 0;
    need = std::min<size_t>(need, c.max_demote);
    victims_.clear();
    if (need > 0) {
      find_cold_fast(
          t, need, scan_limit_, &hand_,
          [&](PageIdx i) {
            return t.since_migration(i, e) < min_res_ ? 1e9f : t.score(i, e);
          },
          kZeroScore, &victims_);
    }

    const double page_cost = c.stats.mig_ns_per_page > 0.0 ? c.stats.mig_ns_per_page : mig_cost_ns_;
    for (size_t k = 0; k < cands_.size(); ++k) {
      const float sp = -cands_[k].first;
      float sq = 0.0f;
      bool needs_victim = k >= free_pages;
      if (needs_victim) {
        size_t v = k - free_pages;
        if (v >= victims_.size() || victims_[v].first >= 1e8f) break;  // no (non-recent) victim left
        sq = victims_[v].first;
        if (!(sp > (1.0f + hyst_) * sq + margin_)) break;  // later pairs are only worse
      }
      if (cost_gate_) {
        double benefit = double(sp - sq) * sample_scale_ * horizon_ * delta_ns_;
        double cost = page_cost * (needs_victim ? 2.0 : 1.0);
        if (!(benefit > cost)) break;
      }
      out.promote.push_back(cands_[k].second);
      if (needs_victim) out.demote.push_back(victims_[k - free_pages].second);
    }
  }

  const char* name() const override { return "topk"; }
  std::string metrics_json() const override { return guard_.json(); }

 private:
  ThrashGuard guard_;
  float min_score_ = 0.5f, hyst_ = 0.25f, margin_ = 0.25f;
  uint32_t min_res_ = 2;
  bool cost_gate_ = true;
  double sample_scale_ = 1.0, horizon_ = 4.0, delta_ns_ = 85.0, mig_cost_ns_ = 8000.0;
  size_t scan_limit_ = size_t(1) << 22;
  PageIdx hand_ = 0;
  std::vector<std::pair<float, PageIdx>> cands_, victims_;
};

}  // namespace

std::unique_ptr<Policy> make_topk_policy() { return std::make_unique<TopKPolicy>(); }

}  // namespace tierd
