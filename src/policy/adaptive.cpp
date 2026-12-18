// adaptive: topk-style relative ranking whose *evidence requirement* adapts to the observed
// payoff of its own swaps. Motivation: the evidence a promotion needs depends on how densely
// pages are sampled relative to the footprint. One sample is
// enough on GUPS at period 5003 (hot pages dominate the samples) but is noise on GAP-bfs
// (~0.5 samples per page per run), where single-sample swaps evict useful first-touch pages.
// No fixed threshold fits both, so the threshold is a feedback loop:
//
//   candidates  slow pages touched this epoch, touched in >= need of the last `window` epochs,
//               score >= min_score; need = base_touches + level
//   level       0..guard_levels, driven by the thrash guard in ladder mode (policy_util.h):
//               swap lift (touch rate of promoted vs demoted pages, measured guard_delay epochs
//               later) < guard_lift raises it, > guard_lift_hi lowers it, a failure at the top
//               level closes promotions, a phase change (slow-tier share jump) resets it to 0
//   score       ARMS-like dual EWMA blend w*short + (1-w)*long; w = w_recent for
//               `recent_epochs` after a phase change (react), else w_hist (trust history)
//   swap        like topk: p replaces victim q if score_p > (1+hyst)*score_q + margin;
//               victims are the lowest-scored fast pages outside min_residency
//
// Parameters (defaults): window=8 base_touches=1 min_score=0.2 hyst=0.25 margin=0.25
//   min_residency=2 w_hist=0.3 w_recent=0.8 recent_epochs=20 scan_limit=4194304
//   guard=1 guard_levels=3 guard_min_pages=256 guard_decay=10 (+ all other guard_* parameters;
//   guard_decay=0 turns the decay off)
#include <algorithm>

#include "policy/policies.h"
#include "policy/policy_util.h"

namespace tierd {
namespace {

class AdaptivePolicy : public Policy {
 public:
  void configure(const Params& p) override {
    Params g = p;
    if (!g.has("guard")) g.set("guard", "1");
    if (!g.has("guard_levels")) g.set("guard_levels", "3");
    if (!g.has("guard_min_pages")) g.set("guard_min_pages", "256");
    // Lower a raised ladder level after 10 epochs without a judgement (guard_decay=0 turns this off).
    if (!g.has("guard_decay")) g.set("guard_decay", "10");
    guard_.configure(g);
    window_ = unsigned(std::min<int64_t>(8, std::max<int64_t>(1, p.integer("window", window_))));
    base_touches_ = int(std::max<int64_t>(1, p.integer("base_touches", base_touches_)));
    min_score_ = float(p.num("min_score", min_score_));
    hyst_ = float(p.num("hyst", hyst_));
    margin_ = float(p.num("margin", margin_));
    min_res_ = uint32_t(p.integer("min_residency", min_res_));
    w_hist_ = float(p.num("w_hist", w_hist_));
    w_recent_ = float(p.num("w_recent", w_recent_));
    recent_epochs_ = uint32_t(p.integer("recent_epochs", recent_epochs_));
    scan_limit_ = size_t(p.integer("scan_limit", int64_t(scan_limit_)));
  }

  void decide(const EpochCtx& c, Decision& out) override {
    out.clear();
    if (!guard_.allow(c)) return;
    decide_impl(c, out);
    guard_.record(c.epoch, out.promote, out.demote);
  }

  const char* name() const override { return "adaptive"; }
  std::string metrics_json() const override {
    char buf[96];
    std::snprintf(buf, sizeof buf, ",\"ad_need\":%d,\"ad_w\":%.2f", last_need_, last_w_);
    return guard_.json() + buf;
  }

 private:
  void decide_impl(const EpochCtx& c, Decision& out) {
    const PageTable& t = *c.table;
    const uint32_t e = c.epoch;
    const uint8_t mask = uint8_t(window_ >= 8 ? 0xFFu : ((1u << window_) - 1u));
    const int need = base_touches_ + int(guard_.level());
    const uint32_t lp = guard_.last_phase_epoch();
    const float w = (lp != 0 && e - lp < recent_epochs_) ? w_recent_ : w_hist_;
    last_need_ = need;
    last_w_ = w;
    auto score = [&](PageIdx i) { return w * t.ewma_s_at(i, e) + (1.0f - w) * t.ewma_l_at(i, e); };

    cands_.clear();
    for (PageIdx i : t.touched()) {
      if (t.tier_of(i) != Tier::Slow) continue;
      if (t.since_migration(i, e) < min_res_) continue;
      if (popcount8(uint8_t(t.hist_at(i, e) & mask)) < need) continue;
      float s = score(i);
      if (s >= min_score_) cands_.emplace_back(-s, i);  // hottest first after sort
    }
    std::sort(cands_.begin(), cands_.end());
    if (cands_.size() > c.max_promote) cands_.resize(c.max_promote);
    if (cands_.empty()) return;

    size_t free_pages =
        c.fast_cap_pages > c.fast_used_pages ? size_t(c.fast_cap_pages - c.fast_used_pages) : 0;
    size_t nv = cands_.size() > free_pages ? cands_.size() - free_pages : 0;
    nv = std::min<size_t>(nv, c.max_demote);
    victims_.clear();
    if (nv > 0) {
      find_cold_fast(
          t, nv, scan_limit_, &hand_,
          [&](PageIdx i) { return t.since_migration(i, e) < min_res_ ? 1e9f : score(i); },
          kZeroScore, &victims_);
    }

    for (size_t k = 0; k < cands_.size(); ++k) {
      const float sp = -cands_[k].first;
      const bool needs_victim = k >= free_pages;
      if (needs_victim) {
        size_t v = k - free_pages;
        if (v >= victims_.size() || victims_[v].first >= 1e8f) break;  // no eligible victim left
        if (!(sp > (1.0f + hyst_) * victims_[v].first + margin_)) break;  // later pairs only worse
        out.demote.push_back(victims_[v].second);
      }
      out.promote.push_back(cands_[k].second);
    }
  }

  ThrashGuard guard_;
  unsigned window_ = 8;
  int base_touches_ = 1;
  float min_score_ = 0.2f, hyst_ = 0.25f, margin_ = 0.25f;
  uint32_t min_res_ = 2;
  float w_hist_ = 0.3f, w_recent_ = 0.8f;
  uint32_t recent_epochs_ = 20;
  size_t scan_limit_ = size_t(1) << 22;
  PageIdx hand_ = 0;
  int last_need_ = 0;
  float last_w_ = 0.0f;
  std::vector<std::pair<float, PageIdx>> cands_, victims_;
};

}  // namespace

std::unique_ptr<Policy> make_adaptive_policy() { return std::make_unique<AdaptivePolicy>(); }

}  // namespace tierd
