// tierd command-line entry point. See docs/architecture.md section 8.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "common/util.h"
#include "daemon/runner.h"
#include "policy/policy.h"

namespace {

void usage() {
  std::fputs(
      "usage: tierd (--pid PID | --replay TRACE) [options]\n"
      "  --backend numa|shadow     (default numa; replay forces shadow)\n"
      "  --signal pebs|pebs-lat|abit   (replay: pebs-lat only turns on latency weighting)\n"
      "  --policy none|threshold|recency|topk|adaptive|pingpong   --param key=value (repeatable)\n"
      "  --fast-node N --slow-node N       (default 0 / 1)\n"
      "  --fast-ratio R | --fast-cap-mb N  fast tier size (R = fast / tracked RSS)\n"
      "  --fast-free-floor-mb N            numa: keep the fast node's MemFree >= N MB (0 = off)\n"
      "  --fast-free-floor-net 0|1         floor limits net promotions only; swaps continue (default 0)\n"
      "  --epoch-ms N (500)  --budget-mbps X (1000)  --migrators N (4)\n"
      "  --budget-busy-mbps X --busy-events N   epochs with >= N events migrate at most X MB/s (off)\n"
      "  --cpus LIST (all online)  --period N (1009)  --stores 0|1  --ldlat N (30)\n"
      "  --event \"event=0x..,umask=0x..\"  --lat-ref X (100)\n"
      "  --scan-ms N  --scan-frac F          (abit only)\n"
      "  --min-range-mb N (4)  --range-refresh N (10 epochs, 0=off)\n"
      "  --alpha-s X --alpha-l X --w-s X --w-l X   score EWMA retention / blend\n"
      "  --duration-s S  --out FILE.jsonl  --trace-out FILE\n",
      stderr);
}

}  // namespace

int main(int argc, char** argv) {
  tierd::RunCfg c;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-h" || a == "--help") {
      usage();
      return 0;
    }
    if (a.rfind("--", 0) != 0) {
      usage();
      return 2;
    }
    std::string key, val;
    bool have_val = false;
    size_t eq = a.find('=');
    if (eq != std::string::npos) {
      key = a.substr(2, eq - 2);
      val = a.substr(eq + 1);
      have_val = true;
    } else {
      key = a.substr(2);
    }
    auto next = [&]() -> std::string {
      if (have_val) return val;
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for --%s\n", key.c_str());
        std::exit(2);
      }
      return argv[++i];
    };

    if (key == "pid") c.pid = std::atoi(next().c_str());
    else if (key == "replay") c.replay_path = next();
    else if (key == "backend") c.backend = next();
    else if (key == "signal") c.signal = next();
    else if (key == "policy") c.policy = next();
    else if (key == "param") {
      std::string kv = next();
      if (!c.policy_params.parse(kv)) {
        std::fprintf(stderr, "bad --param '%s' (want key=value)\n", kv.c_str());
        return 2;
      }
    }
    else if (key == "fast-node") c.fast_node = std::atoi(next().c_str());
    else if (key == "slow-node") c.slow_node = std::atoi(next().c_str());
    else if (key == "fast-ratio") c.fast_ratio = std::atof(next().c_str());
    else if (key == "fast-cap-mb") c.fast_cap_mb = std::strtoull(next().c_str(), nullptr, 0);
    else if (key == "fast-free-floor-mb") c.fast_free_floor_mb = std::strtoull(next().c_str(), nullptr, 0);
    else if (key == "fast-free-floor-net") c.fast_free_floor_net = std::atoi(next().c_str()) != 0;
    else if (key == "epoch-ms") c.epoch_ms = uint32_t(std::strtoul(next().c_str(), nullptr, 0));
    else if (key == "budget-mbps") c.budget_mbps = std::atof(next().c_str());
    else if (key == "budget-busy-mbps") c.budget_busy_mbps = std::atof(next().c_str());
    else if (key == "busy-events") c.busy_events = std::strtoull(next().c_str(), nullptr, 0);
    else if (key == "migrators") c.migrators = unsigned(std::strtoul(next().c_str(), nullptr, 0));
    else if (key == "cpus") c.cpus = next();
    else if (key == "period") c.period = std::strtoull(next().c_str(), nullptr, 0);
    else if (key == "stores") c.stores = std::atoi(next().c_str()) != 0;
    else if (key == "ldlat") c.ldlat = uint32_t(std::strtoul(next().c_str(), nullptr, 0));
    else if (key == "event") c.event = next();
    else if (key == "lat-ref") c.lat_ref = std::atof(next().c_str());
    else if (key == "scan-ms") c.scan_ms = uint32_t(std::strtoul(next().c_str(), nullptr, 0));
    else if (key == "scan-frac") c.scan_frac = std::atof(next().c_str());
    else if (key == "min-range-mb") c.min_range_mb = std::strtoull(next().c_str(), nullptr, 0);
    else if (key == "range-refresh") c.range_refresh_epochs = uint32_t(std::strtoul(next().c_str(), nullptr, 0));
    else if (key == "alpha-s") c.alpha_s = float(std::atof(next().c_str()));
    else if (key == "alpha-l") c.alpha_l = float(std::atof(next().c_str()));
    else if (key == "w-s") c.w_s = float(std::atof(next().c_str()));
    else if (key == "w-l") c.w_l = float(std::atof(next().c_str()));
    else if (key == "duration-s") c.duration_s = std::atof(next().c_str());
    else if (key == "out") c.out_path = next();
    else if (key == "trace-out") c.trace_out = next();
    else {
      std::fprintf(stderr, "unknown option --%s\n", key.c_str());
      usage();
      return 2;
    }
  }
  return tierd::run(c);
}
