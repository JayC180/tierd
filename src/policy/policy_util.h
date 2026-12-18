// Helpers shared by policies.
#pragma once

#include <algorithm>
#include <cstdio>
#include <deque>
#include <queue>
#include <string>
#include <utility>
#include <vector>

#include "policy/policy.h"

namespace tierd {

constexpr float kZeroScore = 1e-4f;

// Scans fast-tier pages starting at *hand (wrapping) and returns up to `n` pages with the
// lowest `key(idx)`, coldest first. At most `scan_limit` pages are examined per call; *hand
// advances to where the scan stopped. The scan stops early once `n` pages with
// key <= stop_key have been found. Deterministic: ties resolve by scan order / page index.
template <typename KeyFn>
void find_cold_fast(const PageTable& t, size_t n, size_t scan_limit, PageIdx* hand, KeyFn key,
                    float stop_key, std::vector<std::pair<float, PageIdx>>* out) {
  out->clear();
  const size_t N = t.size();
  if (N == 0 || n == 0) return;
  std::priority_queue<std::pair<float, PageIdx>> heap;  // max-heap: top = warmest kept
  size_t i = (*hand >= N) ? 0 : *hand;
  size_t scanned = 0;
  while (scanned < N && scanned < scan_limit) {
    if (t.tier_of(PageIdx(i)) == Tier::Fast) {
      float k = key(PageIdx(i));
      if (heap.size() < n) {
        heap.emplace(k, PageIdx(i));
      } else if (k < heap.top().first) {
        heap.pop();
        heap.emplace(k, PageIdx(i));
      }
    }
    ++scanned;
    if (++i == N) i = 0;
    if (heap.size() == n && heap.top().first <= stop_key) break;
  }
  *hand = PageIdx(i);
  out->resize(heap.size());
  for (size_t k = heap.size(); k > 0; --k) {
    (*out)[k - 1] = heap.top();
    heap.pop();
  }
}

inline int popcount8(uint8_t v) { return __builtin_popcount(unsigned(v)); }

// Thrash guard ("avoid harm"): stops promotions while swaps are not paying off.
//
// Payoff test. In epoch p the policy promotes a cohort of pages and demotes a cohort of victims
// to make room. `delay` epochs later, measure how often each cohort was touched (sampled) again
// in epochs p+1..p+delay:
//     lift = touch_rate(promoted) / touch_rate(demoted)
// A swap is only worth its two migrations if the promoted page is clearly hotter than the page it
// displaced. lift ~ 1 means the policy is swapping pages of equal heat (streaming/uniform access,
// noise-driven one-sample promotions). When the decayed lift over recent cohorts falls below
// `guard_lift` (given >= `guard_min_pages` pages on both sides and >= `guard_min_hits` touches in
// total, otherwise there is not enough evidence and the guard stays open) promotions are closed
// for `hold` epochs. The hold doubles on consecutive closures (up to `guard_hold_max`) and resets
// once a judgement passes. A jump of the slow-tier sample share by more than `guard_reopen`
// reopens at once, so a genuine hot-set shift is not missed while closed. Promotions into free
// fast-tier space (no victim) are never judged.
//
// (Comparing promoted pages with a strided sample of current slow-tier pages does not work: that
// base is biased to ~0, because the policy itself removes every recently-touched page from the
// slow tier, so the lift looks huge and the guard never closes.)
//
// Ladder mode (guard_levels=L > 0, used by the `adaptive` policy): instead of closing at once,
// a failed judgement raises an evidence level 0..L that the policy reads via level() (e.g. the
// number of extra touched epochs a candidate needs); only a failure at level L closes. A
// judgement with lift > guard_lift_hi lowers the level again; a phase change resets it to 0.
// With guard_levels=0 (default) behaviour is exactly the plain guard.
//
// Parameters: guard=0 guard_lift=2 guard_delay=6 guard_min_pages=512 guard_min_hits=20
//             guard_hold=20 guard_hold_max=80 guard_reopen=0.15 guard_levels=0 guard_lift_hi=3
//             guard_decay=0 (>0: lower a raised level one step after N epochs without a judgement)
//             guard_phase_big=0 (>0: jumps below phase_big*reopen only drop in-flight cohorts and
//             lower the level by one)
// Deterministic (no randomness), so trace replay reproduces the same decisions.
class ThrashGuard {
 public:
  void configure(const Params& p) {
    enabled_ = p.flag("guard", enabled_);
    lift_min_ = p.num("guard_lift", lift_min_);
    delay_ = unsigned(std::min<int64_t>(8, std::max<int64_t>(1, p.integer("guard_delay", delay_))));
    min_pages_ = p.num("guard_min_pages", min_pages_);
    min_hits_ = p.num("guard_min_hits", min_hits_);
    hold0_ = uint32_t(std::max<int64_t>(1, p.integer("guard_hold", hold0_)));
    hold_max_ = uint32_t(std::max<int64_t>(hold0_, p.integer("guard_hold_max", hold_max_)));
    reopen_ = p.num("guard_reopen", reopen_);
    phase_big_ = p.num("guard_phase_big", phase_big_);
    levels_ = uint32_t(std::max<int64_t>(0, p.integer("guard_levels", levels_)));
    lift_hi_ = p.num("guard_lift_hi", lift_hi_);
    decay_ = uint32_t(std::max<int64_t>(0, p.integer("guard_decay", decay_)));
    hold_ = hold0_;
  }

  bool enabled() const { return enabled_; }
  uint32_t closures() const { return closures_; }
  uint32_t level() const { return level_; }
  uint32_t last_phase_epoch() const { return last_phase_epoch_; }

  // Per-epoch diagnostics for the JSONL row ("" when the guard is off).
  std::string json() const {
    if (!enabled_) return std::string();
    char buf[512];
    std::snprintf(buf, sizeof buf,
                  ",\"guard_closed\":%d,\"guard_closures\":%u,\"guard_lift\":%.3f,"
                  "\"guard_np\":%.0f,\"guard_nd\":%.0f,\"guard_hp\":%.1f,\"guard_hd\":%.1f,"
                  "\"guard_last_prate\":%.4f,\"guard_last_drate\":%.4f,\"guard_evals\":%u,"
                  "\"guard_phase\":%u,\"guard_ss\":%.3f,\"guard_ss_base\":%.3f,\"guard_level\":%u",
                  closed_ ? 1 : 0, closures_, lift(), np_, nd_, hp_, hd_, last_prate_,
                  last_drate_, evals_, phase_changes_, ss_, ss_base_, level_);
    return std::string(buf);
  }

  // Call once per epoch before deciding. Returns false while promotions are closed.
  bool allow(const EpochCtx& c) {
    if (!enabled_) return true;
    const PageTable& t = *c.table;
    const uint32_t e = c.epoch;

    // Phase-change detector: fast EWMA of the slow-tier sample share vs a slow baseline EWMA.
    // On a jump, cohorts recorded before it straddle the change (the pages that just turned hot
    // are still low-scored and get picked as victims, so the lift reads < 1): drop them, reset the
    // evidence, reopen, and do not judge for 2*delay epochs.
    bool phase_change = false;
    double jump = 0.0;
    uint64_t ns = c.stats.fast_samples + c.stats.slow_samples;
    if (ns >= 100) {
      double s = c.stats.slow_share();
      if (!have_ss_) {
        ss_ = ss_base_ = s;
        have_ss_ = true;
      } else {
        ss_ = 0.5 * ss_ + 0.5 * s;
        phase_change = ss_ > ss_base_ + reopen_;
        jump = ss_ - ss_base_;
        ss_base_ = phase_change ? ss_ : 0.9 * ss_base_ + 0.1 * ss_;
      }
    }
    if (phase_change) {
      ++phase_changes_;
      // guard_phase_big > 0: only a jump larger than guard_phase_big * guard_reopen is a real
      // hot-set shift (full reset). Smaller jumps (e.g. a new BFS source in GAP) only drop the
      // in-flight cohorts and lower the evidence level by one, so evidence can accumulate.
      const bool big = phase_big_ <= 0.0 || jump > phase_big_ * reopen_;
      std::fprintf(stderr, "[tierd guard] epoch %u: phase change (slow share %.2f)%s\n", e, ss_,
                   closed_ ? ", reopened" : "");
      closed_ = false;
      last_activity_ = e;
      cohorts_.clear();
      if (big) np_ = nd_ = hp_ = hd_ = 0.0;
      if (big) hold_ = hold0_;
      grace_until_ = e + (big ? 2 * delay_ : delay_);
      if (big) last_phase_epoch_ = e;
      if (big) {
        if (level_ != 0) std::fprintf(stderr, "[tierd guard] epoch %u: level %u -> 0\n", e, level_);
        level_ = 0;
      } else if (level_ > 0) {
        std::fprintf(stderr, "[tierd guard] epoch %u: level %u -> %u (small phase change)\n", e,
                     level_, level_ - 1);
        --level_;
      }
    }
    while (!cohorts_.empty() && e - cohorts_.front().epoch >= delay_) {
      evaluate(t, e, cohorts_.front());
      cohorts_.pop_front();
    }

    if (closed_) {
      if (e >= closed_until_) {
        std::fprintf(stderr, "[tierd guard] epoch %u: reopened (hold expired)\n", e);
        closed_ = false;
        np_ = nd_ = hp_ = hd_ = 0.0;
      }
    } else if (e >= grace_until_ && np_ >= min_pages_ && nd_ >= min_pages_ &&
               hp_ + hd_ >= min_hits_) {
      const double l = lift();
      last_activity_ = e;
      if (l < lift_min_ && level_ < levels_) {
        ++level_;
        last_activity_ = e;
        std::fprintf(stderr, "[tierd guard] epoch %u: level %u -> %u (lift %.2f)\n", e, level_ - 1,
                     level_, l);
        cohorts_.clear();  // chosen under the old level
        np_ = nd_ = hp_ = hd_ = 0.0;
      } else if (l < lift_min_) {
        closed_ = true;
        closed_until_ = e + hold_;
        ++closures_;
        std::fprintf(stderr,
                     "[tierd guard] epoch %u: CLOSED for %u epochs (lift %.2f: promoted %.4f vs "
                     "demoted %.4f touches/page over %.0f/%.0f pages)\n",
                     e, hold_, l, (hp_ + 0.5) / (np_ + 1.0), (hd_ + 0.5) / (nd_ + 1.0), np_, nd_);
        hold_ = std::min(hold_ * 2, hold_max_);
      } else {
        hold_ = hold0_;
        if (levels_ > 0 && level_ > 0 && l > lift_hi_) {
          --level_;
          std::fprintf(stderr, "[tierd guard] epoch %u: level %u -> %u (lift %.2f)\n", e, level_ + 1,
                       level_, l);
          cohorts_.clear();
          np_ = nd_ = hp_ = hd_ = 0.0;
        }
      }
    }
    // Starvation decay (opt-in, guard_decay=N): at a raised level so few pages move that the lift
    // can never be judged (< guard_min_pages per side), the level would stay raised forever. Probe
    // by lowering it one step after N epochs without a judgement.
    if (decay_ > 0 && level_ > 0 && !closed_ && e >= last_activity_ + decay_) {
      std::fprintf(stderr, "[tierd guard] epoch %u: level %u -> %u (decay: no judgement for %u epochs)\n",
                   e, level_, level_ - 1, decay_);
      --level_;
      last_activity_ = e;
      cohorts_.clear();
      np_ = nd_ = hp_ = hd_ = 0.0;
    }
    return !closed_;
  }

  // Call with the pages promoted and demoted this epoch (after deciding).
  void record(uint32_t epoch, const std::vector<PageIdx>& promoted,
              const std::vector<PageIdx>& demoted) {
    if (!enabled_ || promoted.empty()) return;
    cohorts_.push_back(Cohort{epoch, promoted, demoted});
  }

 private:
  struct Cohort {
    uint32_t epoch;
    std::vector<PageIdx> promoted, demoted;
  };

  double lift() const {
    if (np_ <= 0.0 || nd_ <= 0.0) return -1.0;
    return ((hp_ + 0.5) / (np_ + 1.0)) / ((hd_ + 0.5) / (nd_ + 1.0));
  }

  static size_t touched_in(const PageTable& t, uint32_t e, uint8_t mask,
                           const std::vector<PageIdx>& v) {
    size_t h = 0;
    for (PageIdx i : v)
      if (i < t.size() && (t.hist_at(i, e) & mask)) ++h;
    return h;
  }

  void evaluate(const PageTable& t, uint32_t e, const Cohort& co) {
    unsigned k = std::min<uint32_t>(8u, e - co.epoch);
    const uint8_t mask = uint8_t(k >= 8 ? 0xFFu : ((1u << k) - 1u));
    const size_t hp = touched_in(t, e, mask, co.promoted);
    const size_t hd = touched_in(t, e, mask, co.demoted);
    const double np = double(co.promoted.size()), nd = double(co.demoted.size());
    last_prate_ = np > 0.0 ? double(hp) / np : 0.0;
    last_drate_ = nd > 0.0 ? double(hd) / nd : 0.0;
    ++evals_;
    np_ = np_ * 0.8 + np;
    nd_ = nd_ * 0.8 + nd;
    hp_ = hp_ * 0.8 + double(hp);
    hd_ = hd_ * 0.8 + double(hd);
  }

  bool enabled_ = false;
  double lift_min_ = 2.0, min_pages_ = 512.0, min_hits_ = 20.0, reopen_ = 0.15, phase_big_ = 0.0;
  unsigned delay_ = 6;
  uint32_t hold0_ = 20, hold_max_ = 80, hold_ = 20;
  bool closed_ = false;
  uint32_t closed_until_ = 0, closures_ = 0;
  double ss_ = 0.0, ss_base_ = 0.0;
  uint32_t grace_until_ = 0, phase_changes_ = 0;
  uint32_t levels_ = 0, level_ = 0, last_phase_epoch_ = 0, decay_ = 0, last_activity_ = 0;
  double lift_hi_ = 3.0;
  bool have_ss_ = false;
  double np_ = 0.0, nd_ = 0.0, hp_ = 0.0, hd_ = 0.0;
  double last_prate_ = 0.0, last_drate_ = 0.0;
  uint32_t evals_ = 0;
  std::deque<Cohort> cohorts_;
};

}  // namespace tierd
