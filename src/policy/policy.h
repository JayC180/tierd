// Policy interface. A policy is a deterministic function of the page table and budget.
// See docs/architecture.md section 6.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "common/params.h"
#include "common/types.h"
#include "state/page_table.h"

namespace tierd {

struct EpochStats {
  uint64_t events = 0;
  uint64_t fast_samples = 0, slow_samples = 0, unk_samples = 0;
  uint64_t dropped = 0;
  double mig_ns_per_page = 0.0;  // EWMA of measured wall ns per migrated page (0 = unknown)

  // Fraction of sampled accesses that hit slow-tier pages (0 if no samples).
  double slow_share() const {
    uint64_t t = fast_samples + slow_samples;
    return t ? double(slow_samples) / double(t) : 0.0;
  }
};

struct EpochCtx {
  uint32_t epoch = 0;
  double epoch_sec = 0.5;
  const PageTable* table = nullptr;
  uint64_t fast_cap_pages = 0;
  uint64_t fast_used_pages = 0;
  uint32_t max_promote = 0;  // per-epoch budget in pages, from --budget-mbps
  uint32_t max_demote = 0;
  EpochStats stats;
};

struct Decision {
  std::vector<PageIdx> promote;  // slow -> fast, best first
  std::vector<PageIdx> demote;   // fast -> slow, coldest first
  void clear() {
    promote.clear();
    demote.clear();
  }
};

class Policy {
 public:
  virtual ~Policy() = default;
  virtual void configure(const Params&) {}
  virtual void decide(const EpochCtx& ctx, Decision& out) = 0;
  virtual const char* name() const = 0;
  // Extra fields appended to the per-epoch JSONL row, as ",\"key\":value,..." (or "").
  virtual std::string metrics_json() const { return std::string(); }
};

// Returns nullptr for an unknown name.
std::unique_ptr<Policy> make_policy(const std::string& name);
std::vector<std::string> policy_names();

}  // namespace tierd
