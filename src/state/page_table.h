// Dense per-page feature table. See docs/architecture.md section 4.
#pragma once

#include <cstdint>
#include <vector>

#include "common/types.h"

namespace tierd {

struct Range {
  uint64_t start;  // inclusive, page aligned
  uint64_t end;    // exclusive, page aligned
  bool operator==(const Range& o) const { return start == o.start && end == o.end; }
};

struct RangeInfo {
  uint64_t start, end;
  PageIdx base;  // index of the first page of this range
};

struct PageRec {
  float ewma_s;         // fast-memory EWMA of effective samples/epoch, valid as of fold_epoch
  float ewma_l;         // slow-memory EWMA
  uint32_t fold_epoch;  // last epoch the page was touched (0 = never)
  uint16_t lat;         // EWMA of mean sample weight (load latency, cycles)
  uint16_t last_mig;    // epoch (mod 2^16) of last migration, 0 = never
  uint16_t cnt;         // events in the open epoch (saturating)
  uint16_t wsum;        // sum of event weights in the open epoch (saturating)
  uint8_t hist;         // touched bits, bit0 = fold_epoch, lazily shifted
  uint8_t tier;         // Tier
  uint16_t pad_;
};
static_assert(sizeof(PageRec) == 24, "PageRec must stay 24 bytes");

// Decides the tier of a page the first time we see it (shadow backend).
struct Placer {
  virtual ~Placer() = default;
  virtual Tier place_new(PageIdx idx) = 0;
};

struct ScoreCfg {
  float alpha_s = 0.3f;  // retention of the fast EWMA (smaller = reacts faster)
  float alpha_l = 0.9f;  // retention of the slow EWMA
  float w_s = 0.5f;      // default blend weights used by score()
  float w_l = 0.5f;
  float lat_ref = 0.0f;  // 0: effective count = event count; else = weight_sum / lat_ref
};

// Per-epoch event counters; reset by take_counters().
struct EpochCounters {
  uint64_t events = 0;
  uint64_t fast = 0, slow = 0, unk = 0;
  uint64_t dropped = 0;  // events outside tracked ranges
};

class PageTable {
 public:
  explicit PageTable(const ScoreCfg& cfg = ScoreCfg());

  // Replaces all state with a fresh table over `ranges` (sorted, disjoint).
  void build(const std::vector<Range>& ranges);
  // Like build() but copies records of pages that exist in both layouts.
  // Call only right after an epoch was fully processed (touched lists are dropped).
  void rebuild(const std::vector<Range>& ranges);

  size_t size() const { return recs_.size(); }
  size_t bytes() const { return recs_.capacity() * sizeof(PageRec); }
  const std::vector<RangeInfo>& ranges() const { return ranges_; }
  std::vector<Range> range_list() const;

  void set_placer(Placer* p) { placer_ = p; }

  // Ingest one event into the open epoch. Returns false if outside tracked ranges.
  bool ingest(const AccessEvent& ev);
  // Close epoch `epoch` (first epoch is 1): fold touched pages into the EWMAs.
  void fold(uint32_t epoch);
  uint32_t epoch() const { return epoch_; }
  // Pages touched in the epoch most recently folded, in first-touch order.
  const std::vector<PageIdx>& touched() const { return folded_; }

  EpochCounters take_counters();

  // --- accessors ---
  const PageRec& rec(PageIdx i) const { return recs_[i]; }
  Tier tier_of(PageIdx i) const { return Tier(recs_[i].tier); }
  void set_tier(PageIdx i, Tier t);
  size_t count(Tier t) const { return tier_count_[unsigned(t)]; }
  void mark_migrated(PageIdx i);  // stamps last_mig with the current epoch

  uint64_t vaddr_of(PageIdx i) const;
  PageIdx index_of(uint64_t vaddr) const;  // kNoPage if untracked

  // --- derived features (valid after fold(epoch)) ---
  uint32_t age(PageIdx i, uint32_t epoch) const;  // epochs since last touch; UINT32_MAX if never
  float ewma_s_at(PageIdx i, uint32_t epoch) const;
  float ewma_l_at(PageIdx i, uint32_t epoch) const;
  float score(PageIdx i, uint32_t epoch) const;  // w_s*ewma_s + w_l*ewma_l, decayed
  uint8_t hist_at(PageIdx i, uint32_t epoch) const;
  uint32_t since_migration(PageIdx i, uint32_t epoch) const;  // UINT32_MAX if never

  const ScoreCfg& cfg() const { return cfg_; }

 private:
  static constexpr uint32_t kMaxGap = 256;
  float pow_s(uint32_t g) const { return g >= kMaxGap ? 0.0f : pow_s_[g]; }
  float pow_l(uint32_t g) const { return g >= kMaxGap ? 0.0f : pow_l_[g]; }
  void recount_tiers();

  ScoreCfg cfg_;
  std::vector<float> pow_s_, pow_l_;
  std::vector<RangeInfo> ranges_;
  std::vector<PageRec> recs_;
  std::vector<PageIdx> open_touched_, folded_;
  EpochCounters ctr_;
  size_t tier_count_[3] = {0, 0, 0};
  uint32_t epoch_ = 0;
  Placer* placer_ = nullptr;
};

}  // namespace tierd
