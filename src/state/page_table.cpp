#include "state/page_table.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace tierd {

PageTable::PageTable(const ScoreCfg& cfg) : cfg_(cfg) {
  pow_s_.resize(kMaxGap);
  pow_l_.resize(kMaxGap);
  for (uint32_t g = 0; g < kMaxGap; ++g) {
    pow_s_[g] = std::pow(cfg_.alpha_s, float(g));
    pow_l_[g] = std::pow(cfg_.alpha_l, float(g));
  }
}

void PageTable::build(const std::vector<Range>& ranges) {
  ranges_.clear();
  uint64_t total = 0;
  for (const Range& r : ranges) {
    RangeInfo ri;
    ri.start = r.start;
    ri.end = r.end;
    ri.base = PageIdx(total);
    ranges_.push_back(ri);
    total += (r.end - r.start) >> kPageShift;
  }
  PageRec zero;
  std::memset(&zero, 0, sizeof zero);
  zero.tier = uint8_t(Tier::Unknown);
  recs_.assign(size_t(total), zero);
  open_touched_.clear();
  folded_.clear();
  ctr_ = EpochCounters();
  recount_tiers();
}

void PageTable::rebuild(const std::vector<Range>& ranges) {
  std::vector<RangeInfo> old_ranges = ranges_;
  std::vector<PageRec> old_recs;
  old_recs.swap(recs_);
  build(ranges);
  // Copy records for the overlap of every (old, new) range pair.
  for (const RangeInfo& n : ranges_) {
    for (const RangeInfo& o : old_ranges) {
      uint64_t lo = std::max(n.start, o.start);
      uint64_t hi = std::min(n.end, o.end);
      if (lo >= hi) continue;
      size_t pages = size_t((hi - lo) >> kPageShift);
      size_t src = size_t(o.base) + size_t((lo - o.start) >> kPageShift);
      size_t dst = size_t(n.base) + size_t((lo - n.start) >> kPageShift);
      std::memcpy(&recs_[dst], &old_recs[src], pages * sizeof(PageRec));
    }
  }
  // Any pending per-epoch counts were dropped with the touched lists.
  for (PageRec& r : recs_) {
    r.cnt = 0;
    r.wsum = 0;
  }
  recount_tiers();
}

std::vector<Range> PageTable::range_list() const {
  std::vector<Range> out;
  out.reserve(ranges_.size());
  for (const RangeInfo& r : ranges_) out.push_back(Range{r.start, r.end});
  return out;
}

void PageTable::recount_tiers() {
  tier_count_[0] = tier_count_[1] = tier_count_[2] = 0;
  for (const PageRec& r : recs_) ++tier_count_[r.tier];
}

void PageTable::set_tier(PageIdx i, Tier t) {
  PageRec& r = recs_[i];
  if (r.tier == uint8_t(t)) return;
  --tier_count_[r.tier];
  ++tier_count_[unsigned(t)];
  r.tier = uint8_t(t);
}

void PageTable::mark_migrated(PageIdx i) {
  uint16_t e = uint16_t(epoch_);
  recs_[i].last_mig = e == 0 ? 1 : e;
}

PageIdx PageTable::index_of(uint64_t va) const {
  size_t lo = 0, hi = ranges_.size();
  while (lo < hi) {  // first range with start > va
    size_t mid = (lo + hi) / 2;
    if (ranges_[mid].start <= va) lo = mid + 1; else hi = mid;
  }
  if (lo == 0) return kNoPage;
  const RangeInfo& r = ranges_[lo - 1];
  if (va >= r.end) return kNoPage;
  return r.base + PageIdx((va - r.start) >> kPageShift);
}

uint64_t PageTable::vaddr_of(PageIdx i) const {
  size_t lo = 0, hi = ranges_.size();
  while (lo < hi) {  // first range with base > i
    size_t mid = (lo + hi) / 2;
    if (ranges_[mid].base <= i) lo = mid + 1; else hi = mid;
  }
  if (lo == 0) return 0;
  const RangeInfo& r = ranges_[lo - 1];
  return r.start + (uint64_t(i - r.base) << kPageShift);
}

bool PageTable::ingest(const AccessEvent& ev) {
  PageIdx i = index_of(ev.vaddr);
  if (i == kNoPage) {
    ++ctr_.dropped;
    return false;
  }
  PageRec& r = recs_[i];
  if (r.tier == uint8_t(Tier::Unknown) && placer_) set_tier(i, placer_->place_new(i));
  ++ctr_.events;
  switch (Tier(r.tier)) {
    case Tier::Fast: ++ctr_.fast; break;
    case Tier::Slow: ++ctr_.slow; break;
    default: ++ctr_.unk; break;
  }
  if (r.cnt == 0) open_touched_.push_back(i);
  if (r.cnt != 0xFFFF) ++r.cnt;
  uint32_t ws = uint32_t(r.wsum) + ev.weight;
  r.wsum = ws > 0xFFFFu ? uint16_t(0xFFFF) : uint16_t(ws);
  return true;
}

void PageTable::fold(uint32_t epoch) {
  epoch_ = epoch;
  folded_.clear();
  for (PageIdx i : open_touched_) {
    PageRec& r = recs_[i];
    // Untouched epochs since the last fold each multiply the EWMAs by alpha.
    uint32_t gap = (r.fold_epoch == 0) ? 0 : (epoch - r.fold_epoch - 1);
    float eff = cfg_.lat_ref > 0.0f ? float(r.wsum) / cfg_.lat_ref : float(r.cnt);
    r.ewma_s = cfg_.alpha_s * r.ewma_s * pow_s(gap) + (1.0f - cfg_.alpha_s) * eff;
    r.ewma_l = cfg_.alpha_l * r.ewma_l * pow_l(gap) + (1.0f - cfg_.alpha_l) * eff;

    uint32_t shift = (r.fold_epoch == 0) ? 1 : (epoch - r.fold_epoch);
    r.hist = shift >= 8 ? uint8_t(1) : uint8_t((uint32_t(r.hist) << shift) | 1u);

    uint32_t mean = r.cnt ? uint32_t(r.wsum) / r.cnt : 0;
    r.lat = r.lat == 0 ? uint16_t(mean) : uint16_t((uint32_t(r.lat) + mean) / 2);

    r.cnt = 0;
    r.wsum = 0;
    r.fold_epoch = epoch;
    folded_.push_back(i);
  }
  open_touched_.clear();
}

EpochCounters PageTable::take_counters() {
  EpochCounters c = ctr_;
  ctr_ = EpochCounters();
  return c;
}

uint32_t PageTable::age(PageIdx i, uint32_t epoch) const {
  uint32_t f = recs_[i].fold_epoch;
  return f == 0 ? UINT32_MAX : epoch - f;
}

float PageTable::ewma_s_at(PageIdx i, uint32_t epoch) const {
  const PageRec& r = recs_[i];
  if (r.fold_epoch == 0) return 0.0f;
  return r.ewma_s * pow_s(epoch - r.fold_epoch);
}

float PageTable::ewma_l_at(PageIdx i, uint32_t epoch) const {
  const PageRec& r = recs_[i];
  if (r.fold_epoch == 0) return 0.0f;
  return r.ewma_l * pow_l(epoch - r.fold_epoch);
}

float PageTable::score(PageIdx i, uint32_t epoch) const {
  return cfg_.w_s * ewma_s_at(i, epoch) + cfg_.w_l * ewma_l_at(i, epoch);
}

uint8_t PageTable::hist_at(PageIdx i, uint32_t epoch) const {
  const PageRec& r = recs_[i];
  if (r.fold_epoch == 0) return 0;
  uint32_t g = epoch - r.fold_epoch;
  return g >= 8 ? uint8_t(0) : uint8_t(uint32_t(r.hist) << g);
}

uint32_t PageTable::since_migration(PageIdx i, uint32_t epoch) const {
  uint16_t m = recs_[i].last_mig;
  if (m == 0) return UINT32_MAX;
  return uint16_t(uint16_t(epoch) - m);  // wrap-safe in 16 bits
}

}  // namespace tierd
