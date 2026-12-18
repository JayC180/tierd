// Accessed-bit signal via /proc/pid/pagemap + /sys/kernel/mm/page_idle/bitmap.
// Each sweep reports pages accessed since the previous sweep and re-arms them.
// Needs root and CONFIG_IDLE_PAGE_TRACKING. Re-arming clears PTE accessed bits,
// which perturbs kernel LRU aging (irrelevant with swap off).
#pragma once

#include <sys/types.h>

#include "signals/signal_source.h"
#include "state/page_table.h"

namespace tierd {

class IdleScanner : public SignalSource {
 public:
  // frac in (0,1]: fraction of tracked pages swept per interval (rotating window).
  IdleScanner(pid_t pid, const PageTable* table, uint64_t interval_ns, double frac);
  ~IdleScanner() override;

  bool open(std::string* err) override;
  void poll(uint64_t now_ns, std::vector<AccessEvent>& out) override;
  const char* name() const override { return "idle"; }

  uint64_t sweeps() const { return sweeps_done_; }
  uint64_t errors() const { return errors_; }

 private:
  void sweep(uint64_t now_ns, std::vector<AccessEvent>& out);

  pid_t pid_;
  const PageTable* table_;
  uint64_t interval_ns_;
  double frac_;
  int pagemap_fd_ = -1;
  int idle_fd_ = -1;
  bool swept_once_ = false;
  uint64_t last_sweep_ns_ = 0;
  PageIdx cursor_ = 0;
  uint64_t sweeps_done_ = 0;
  uint64_t warmup_sweeps_ = 1;  // first pass only arms; its bits are meaningless
  uint64_t errors_ = 0;
};

}  // namespace tierd
