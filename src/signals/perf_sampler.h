// PEBS-based sampler (perf_event_open, Intel mem-loads / mem-stores).
#pragma once

#include <sys/types.h>

#include <string>
#include <vector>

#include "signals/signal_source.h"

struct perf_event_attr;  // <linux/perf_event.h>

namespace tierd {

struct PerfSamplerCfg {
  pid_t tgid = 0;
  std::vector<int> cpus;         // CPUs to sample (workload should be pinned there)
  uint64_t period = 1009;        // one sample per `period` events
  bool stores = false;           // also sample stores
  uint32_t ldlat = 30;           // load-latency threshold in cycles (mem-loads only)
  std::string load_event;        // "" = sysfs alias "mem-loads"; else "event=0xd1,umask=0x20"
  uint32_t store_weight = 1;     // weight given to store samples (set to lat_ref for neutrality)
  unsigned ring_log2 = 8;        // data area = 2^ring_log2 pages per event (default 1 MiB)
};

class PerfSampler : public SignalSource {
 public:
  explicit PerfSampler(const PerfSamplerCfg& cfg) : cfg_(cfg) {}
  ~PerfSampler() override;

  bool open(std::string* err) override;
  void poll(uint64_t now_ns, std::vector<AccessEvent>& out) override;
  uint64_t lost() const override { return lost_; }
  const char* name() const override { return "perf"; }

  uint64_t throttled() const { return throttled_; }

 private:
  struct Ring {
    int fd = -1;
    void* base = nullptr;
    size_t map_len = 0;
    size_t data_size = 0;
    bool is_store = false;
  };

  bool open_one(int cpu, const perf_event_attr& proto, bool is_store, std::string* err);
  void drain(Ring& r, std::vector<AccessEvent>& out);

  PerfSamplerCfg cfg_;
  std::vector<Ring> rings_;
  uint64_t lost_ = 0;
  uint64_t throttled_ = 0;
  uint64_t page_size_ = 4096;
};

}  // namespace tierd
