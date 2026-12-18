// Epoch loop wiring signals, page table, policy and actuator together.
// See docs/architecture.md sections 2 and 8.
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <string>

#include "common/params.h"

namespace tierd {

struct RunCfg {
  // target
  pid_t pid = 0;
  std::string replay_path;  // non-empty: replay a trace (shadow backend, virtual clock)

  // pipeline
  std::string backend = "numa";  // numa | shadow
  std::string signal = "pebs";   // pebs | pebs-lat | abit   (replay: only decides lat weighting)
  std::string policy = "topk";
  Params policy_params;

  // tiers
  int fast_node = 0;
  int slow_node = 1;
  double fast_ratio = 0.0;    // fast capacity / tracked pages (e.g. 0.125 = "1:8 of RSS")
  uint64_t fast_cap_mb = 0;   // alternative to fast_ratio
  // numa backend only: never promote the fast node's real MemFree below this many MB (0 = off).
  // The software cap above only knows tierd's own budget; the workload's new allocations and the
  // kernel also live on the fast node, and filling it leaves them no room there.
  uint64_t fast_free_floor_mb = 0;
  // Opt-in: apply the floor to net growth of the fast tier only. The policy is told the fast tier has
  // only max(0, MemFree - floor) free slots (so it pairs further promotions with demotions), and each epoch may
  // promote at most that spare plus the pages it just demoted. Swaps keep going below the floor; filling stops.
  bool fast_free_floor_net = false;

  // timing and budget
  uint32_t epoch_ms = 0;      // 0 = 500 live, trace header value in replay
  double budget_mbps = 1000.0;
  // load-aware budget (opt-in): an epoch whose PEBS events >= busy_events (the server is busy) migrates at most
  // budget_busy_mbps instead of budget_mbps. Off unless both are > 0.
  double budget_busy_mbps = 0.0;
  uint64_t busy_events = 0;
  unsigned migrators = 4;

  // signal parameters
  std::string cpus;           // "" = all online CPUs
  uint64_t period = 1009;
  bool stores = false;
  uint32_t ldlat = 30;
  std::string event;          // "" = sysfs alias mem-loads
  double lat_ref = 100.0;     // cycles; used when signal == pebs-lat
  uint32_t scan_ms = 0;       // abit sweep interval, 0 = one epoch
  double scan_frac = 1.0;

  // table / score
  uint64_t min_range_mb = 4;
  float alpha_s = 0.3f, alpha_l = 0.9f, w_s = 0.5f, w_l = 0.5f;
  uint32_t range_refresh_epochs = 10;  // 0 = never

  // run control / output
  double duration_s = 0.0;    // 0 = until the workload exits or a signal arrives
  std::string out_path;       // JSONL metrics, "" = stdout
  std::string trace_out;      // record ingested events
};

// Returns a process exit code.
int run(const RunCfg& cfg);

}  // namespace tierd
