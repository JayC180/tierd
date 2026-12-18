#include "daemon/runner.h"

#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "actuator/actuator.h"
#include "actuator/numa_actuator.h"
#include "actuator/shadow_actuator.h"
#include "common/util.h"
#include "policy/policy.h"
#include "signals/idle_scanner.h"
#include "signals/perf_sampler.h"
#include "signals/trace_io.h"
#include "state/page_table.h"

namespace tierd {
namespace {

volatile std::sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

// MemFree of a NUMA node in MB from sysfs, -1 if unreadable.
long node_free_mb(int node) {
  std::string txt;
  if (!read_file("/sys/devices/system/node/node" + std::to_string(node) + "/meminfo", &txt)) return -1;
  const size_t p = txt.find("MemFree:");
  if (p == std::string::npos) return -1;
  return std::strtol(txt.c_str() + p + 8, nullptr, 10) / 1024;  // kB -> MB
}

// Private anonymous read-write mappings >= min_bytes of `pid` (heap, mmap arenas).
std::vector<Range> read_ranges(pid_t pid, uint64_t min_bytes, std::string* err) {
  std::string txt;
  if (!read_file("/proc/" + std::to_string(pid) + "/maps", &txt)) {
    *err = "cannot read /proc/" + std::to_string(pid) + "/maps";
    return {};
  }
  std::vector<Range> out;
  size_t pos = 0;
  while (pos < txt.size()) {
    size_t nl = txt.find('\n', pos);
    if (nl == std::string::npos) nl = txt.size();
    std::string line = txt.substr(pos, nl - pos);
    pos = nl + 1;

    unsigned long long s = 0, e = 0, off = 0, inode = 0;
    char perms[8] = {0}, dev[16] = {0};
    int consumed = 0;
    if (std::sscanf(line.c_str(), "%llx-%llx %7s %llx %15s %llu %n", &s, &e, perms, &off, dev,
                    &inode, &consumed) != 6)
      continue;
    std::string path = (consumed > 0 && size_t(consumed) <= line.size()) ? trim(line.substr(size_t(consumed))) : "";
    if (perms[0] != 'r' || perms[1] != 'w' || perms[3] != 'p') continue;
    if (inode != 0) continue;
    if (!path.empty() && path != "[heap]" && path.rfind("[anon", 0) != 0) continue;
    if (e - s < min_bytes) continue;
    out.push_back(Range{uint64_t(s), uint64_t(e)});
  }
  return out;
}

std::string json_escape(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '"' || c == '\\') o.push_back('\\');
    o.push_back(c);
  }
  return o;
}

double cpu_seconds(const timeval& tv) { return double(tv.tv_sec) + double(tv.tv_usec) * 1e-6; }

}  // namespace

int run(const RunCfg& cfg_in) {
  RunCfg cfg = cfg_in;
  const bool replay = !cfg.replay_path.empty();
  std::string err;

  struct sigaction sa;
  std::memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_signal;
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);

  // ---- ranges and epoch length -------------------------------------------------------
  std::unique_ptr<TraceSource> trace;
  std::vector<Range> ranges;
  uint64_t epoch_ns = uint64_t(cfg.epoch_ms) * 1000000ull;
  if (replay) {
    trace.reset(new TraceSource(cfg.replay_path));
    if (!trace->open(&err)) {
      LOGE("%s", err.c_str());
      return 2;
    }
    ranges = trace->ranges();
    if (epoch_ns == 0) epoch_ns = trace->epoch_ns();
    cfg.backend = "shadow";
  } else {
    if (cfg.pid <= 0) {
      LOGE("need --pid (or --replay FILE)");
      return 2;
    }
    ranges = read_ranges(cfg.pid, cfg.min_range_mb << 20, &err);
    if (ranges.empty()) {
      LOGE("no tracked ranges for pid %d (%s); is the workload resident? try --min-range-mb",
           int(cfg.pid), err.c_str());
      return 2;
    }
  }
  if (epoch_ns == 0) epoch_ns = 500ull * 1000000ull;
  const double epoch_sec = double(epoch_ns) * 1e-9;

  // ---- page table and capacity -------------------------------------------------------
  const bool weighted = cfg.signal == "pebs-lat";
  ScoreCfg sc;
  sc.alpha_s = cfg.alpha_s;
  sc.alpha_l = cfg.alpha_l;
  sc.w_s = cfg.w_s;
  sc.w_l = cfg.w_l;
  sc.lat_ref = weighted ? float(cfg.lat_ref) : 0.0f;
  PageTable table(sc);
  table.build(ranges);

  const uint64_t total_pages = table.size();
  uint64_t cap = cfg.fast_cap_mb ? (cfg.fast_cap_mb << 20) / kPageSize
                                 : uint64_t(cfg.fast_ratio * double(total_pages));
  if (cap == 0) {
    LOGE("need --fast-ratio R (0<R<=1) or --fast-cap-mb N");
    return 2;
  }
  LOGI("tracking %llu pages (%.2f GiB) in %zu ranges; fast capacity %llu pages (%.2f GiB)",
       (unsigned long long)total_pages, double(total_pages) * kPageSize / double(1ull << 30),
       ranges.size(), (unsigned long long)cap, double(cap) * kPageSize / double(1ull << 30));

  // ---- actuator ----------------------------------------------------------------------
  std::unique_ptr<Actuator> act;
  if (cfg.backend == "numa") {
    NumaCfg nc;
    nc.pid = cfg.pid;
    nc.fast_node = cfg.fast_node;
    nc.slow_node = cfg.slow_node;
    nc.migrators = std::max(1u, cfg.migrators);
    act.reset(new NumaActuator(nc));
  } else if (cfg.backend == "shadow") {
    act.reset(new ShadowActuator(cap));
  } else {
    LOGE("unknown --backend '%s' (numa|shadow)", cfg.backend.c_str());
    return 2;
  }
  if (!act->attach(table, &err)) {
    LOGE("actuator attach failed: %s", err.c_str());
    return 3;
  }
  if (table.count(Tier::Fast) > cap)
    LOGW("%zu pages already on the fast tier but capacity is %llu: is tierhog running, and is "
         "the workload using two NUMA nodes? (single-node machine: use --backend shadow)",
         table.count(Tier::Fast), (unsigned long long)cap);

  // ---- signal source -----------------------------------------------------------------
  std::unique_ptr<SignalSource> live;
  SignalSource* source = nullptr;
  if (replay) {
    source = trace.get();
  } else {
    if (cfg.signal == "pebs" || cfg.signal == "pebs-lat") {
      PerfSamplerCfg pc;
      pc.tgid = cfg.pid;
      if (cfg.cpus.empty()) {
        std::string online;
        read_file("/sys/devices/system/cpu/online", &online);
        pc.cpus = parse_cpu_list(online);
      } else {
        pc.cpus = parse_cpu_list(cfg.cpus);
      }
      pc.period = cfg.period;
      pc.stores = cfg.stores;
      pc.ldlat = cfg.ldlat;
      // `pebs`: retired loads that miss L3 (MEM_LOAD_RETIRED.L3_MISS; same encoding on
      // Haswell..Ice Lake). The load-latency event (mem-loads, used by `pebs-lat` for its
      // weight field) undercounts ~50x on Skylake-SP because the hardware tags one load at a time.
      pc.load_event = !cfg.event.empty() ? cfg.event
                      : (cfg.signal == "pebs") ? std::string("event=0xd1,umask=0x20")
                                               : std::string();
      pc.store_weight = weighted ? uint32_t(cfg.lat_ref) : 1u;  // neutral weight for stores
      live.reset(new PerfSampler(pc));
    } else if (cfg.signal == "abit") {
      uint64_t scan_ns = cfg.scan_ms ? uint64_t(cfg.scan_ms) * 1000000ull : epoch_ns;
      live.reset(new IdleScanner(cfg.pid, &table, scan_ns, cfg.scan_frac));
    } else {
      LOGE("unknown --signal '%s' (pebs|pebs-lat|abit)", cfg.signal.c_str());
      return 2;
    }
    if (!live->open(&err)) {
      LOGE("signal source '%s': %s", cfg.signal.c_str(), err.c_str());
      return 3;
    }
    source = live.get();
  }

  // ---- policy ------------------------------------------------------------------------
  std::unique_ptr<Policy> policy = make_policy(cfg.policy);
  if (!policy) {
    std::string names;
    for (const std::string& n : policy_names()) names += (names.empty() ? "" : "|") + n;
    LOGE("unknown --policy '%s' (%s)", cfg.policy.c_str(), names.c_str());
    return 2;
  }
  Params pp = cfg.policy_params;
  if (!pp.has("sample_scale"))
    pp.set("sample_scale", cfg.signal == "abit" ? "1" : std::to_string(cfg.period));
  if (cfg.signal == "abit" && !pp.has("cost_gate")) pp.set("cost_gate", "0");
  policy->configure(pp);
  {
    std::string ps;
    for (const auto& kv : pp.all()) ps += " " + kv.first + "=" + kv.second;
    LOGI("build %s %s; policy %s params:%s", __DATE__, __TIME__, cfg.policy.c_str(), ps.c_str());
  }

  // ---- trace recording ---------------------------------------------------------------
  TraceWriter writer;
  bool recording = false;
  if (!replay && !cfg.trace_out.empty()) {
    if (!writer.open(cfg.trace_out, ranges, epoch_ns, &err)) {
      LOGE("%s", err.c_str());
      return 3;
    }
    recording = true;
  }

  // ---- metrics output ----------------------------------------------------------------
  std::FILE* mf = stdout;
  if (!cfg.out_path.empty()) {
    mf = std::fopen(cfg.out_path.c_str(), "w");
    if (!mf) {
      LOGE("cannot open --out %s", cfg.out_path.c_str());
      return 3;
    }
  }
  std::string pstr;
  for (const auto& kv : pp.all()) pstr += kv.first + "=" + kv.second + " ";
  std::fprintf(mf,
               "{\"type\":\"config\",\"backend\":\"%s\",\"signal\":\"%s\",\"policy\":\"%s\","
               "\"params\":\"%s\",\"pid\":%d,\"replay\":%s,\"pages\":%llu,\"fast_cap_pages\":%llu,"
               "\"epoch_ms\":%.1f,\"budget_mbps\":%.1f,\"period\":%llu,\"lat_ref\":%.1f,"
               "\"alpha_s\":%.3f,\"alpha_l\":%.3f,\"w_s\":%.3f,\"w_l\":%.3f}\n",
               act->name(), cfg.signal.c_str(), policy->name(), json_escape(pstr).c_str(),
               int(cfg.pid), replay ? "true" : "false", (unsigned long long)total_pages,
               (unsigned long long)cap, double(epoch_ns) * 1e-6, cfg.budget_mbps,
               (unsigned long long)cfg.period, double(sc.lat_ref), double(cfg.alpha_s),
               double(cfg.alpha_l), double(cfg.w_s), double(cfg.w_l));
  std::fflush(mf);

  // ---- epoch loop --------------------------------------------------------------------
  const uint32_t budget_pages =
      uint32_t(std::max(1.0, cfg.budget_mbps * 1e6 * epoch_sec / double(kPageSize)));
  std::vector<AccessEvent> events;
  Decision dec;
  double mig_ewma = 0.0;
  uint64_t tot_events = 0, tot_prom = 0, tot_dem = 0, tot_fail = 0;
  // Load-aware budget (opt-in): busy epochs (>= busy_events PEBS events) migrate at most budget_busy_mbps.
  const bool busy_on = cfg.budget_busy_mbps > 0 && cfg.busy_events > 0;
  const uint32_t busy_pages =
      uint32_t(std::max(1.0, cfg.budget_busy_mbps * 1e6 * epoch_sec / double(kPageSize)));
  uint64_t tot_busy = 0;
  const bool floor_on = cfg.fast_free_floor_mb > 0 && cfg.backend == "numa";
  uint64_t tot_floor_cut = 0;
  const bool floor_net = floor_on && cfg.fast_free_floor_net;
  if (floor_on)
    LOGI("fast-node free floor %llu MB (%s)", (unsigned long long)cfg.fast_free_floor_mb,
         floor_net ? "net: promotions <= spare + pages demoted this epoch" : "promotions stop below it");
  uint32_t epochs_done = 0;
  const uint64_t t0 = now_ns();

  for (uint32_t epoch = 1;; ++epoch) {
    const uint64_t loop_t0 = now_ns();
    const uint64_t deadline_rel = uint64_t(epoch) * epoch_ns;
    uint64_t ingest_ns = 0;

    if (replay) {
      events.clear();
      source->poll(deadline_rel, events);
      for (const AccessEvent& ev : events) table.ingest(ev);
    } else {
      for (;;) {
        const uint64_t rel = now_ns() - t0;
        const uint64_t a = now_ns();
        events.clear();
        source->poll(rel, events);
        const uint64_t stamp = std::min(rel, deadline_rel - 1);  // keeps replay epoch-exact
        for (AccessEvent& ev : events) {
          ev.t_ns = stamp;
          table.ingest(ev);
          if (recording) writer.write(ev);
        }
        ingest_ns += now_ns() - a;
        if (g_stop || rel >= deadline_rel) break;
        sleep_ns(std::min<uint64_t>(deadline_rel - rel, 20ull * 1000000ull));
      }
      if (g_stop) break;  // partial epoch is not decided
    }

    // ---- close the epoch and decide ----
    const uint64_t fold_t0 = now_ns();
    table.fold(epoch);
    const uint64_t fold_ns = now_ns() - fold_t0;
    const EpochCounters cnt = table.take_counters();

    EpochCtx ctx;
    ctx.epoch = epoch;
    ctx.epoch_sec = epoch_sec;
    ctx.table = &table;
    ctx.fast_cap_pages = cap;
    ctx.fast_used_pages = table.count(Tier::Fast);
    // Net floor (opt-in): read MemFree before deciding and show the policy only the spare above the floor
    // as free fast slots, so it pairs further promotions with demotions instead of asking for fills.
    long net_free_mb = -1;
    size_t net_spare = 0;
    if (floor_net) {
      net_free_mb = node_free_mb(cfg.fast_node);
      if (net_free_mb >= 0) {
        const long spare_mb = net_free_mb - long(cfg.fast_free_floor_mb);
        net_spare = spare_mb > 0 ? size_t(uint64_t(spare_mb) << 20) / kPageSize : 0;
        ctx.fast_cap_pages = std::min<uint64_t>(cap, ctx.fast_used_pages + net_spare);
      }
    }
    uint32_t ep_budget = budget_pages;
    if (busy_on && cnt.events >= cfg.busy_events) {
      ep_budget = busy_pages;
      ++tot_busy;
    }
    ctx.max_promote = ep_budget;
    ctx.max_demote = ep_budget;
    ctx.stats.events = cnt.events;
    ctx.stats.fast_samples = cnt.fast;
    ctx.stats.slow_samples = cnt.slow;
    ctx.stats.unk_samples = cnt.unk;
    ctx.stats.dropped = cnt.dropped;
    ctx.stats.mig_ns_per_page = mig_ewma;

    dec.clear();
    const uint64_t pol_t0 = now_ns();
    policy->decide(ctx, dec);
    const uint64_t pol_ns = now_ns() - pol_t0;

    // Sanity-filter the policy output and enforce the per-epoch budget.
    auto filter = [&](std::vector<PageIdx>& v, Tier want) {
      size_t w = 0;
      for (PageIdx i : v)
        if (w < ep_budget && table.tier_of(i) == want) v[w++] = i;
      v.resize(w);
    };
    filter(dec.demote, Tier::Fast);
    filter(dec.promote, Tier::Slow);
    const size_t demote_req = dec.demote.size();
    const size_t promote_req = dec.promote.size();

    // Demote first to free fast pages, then promote at most what fits.
    MigrateResult rd = act->migrate(table, dec.demote, Tier::Slow);
    const uint64_t used = table.count(Tier::Fast);
    size_t room = cap > used ? size_t(cap - used) : 0;
    long free_mb = -1;
    size_t floor_cut = 0;
    if (floor_net) {
      free_mb = net_free_mb;
      if (free_mb >= 0) {
        const size_t node_room = net_spare + size_t(rd.moved);
        if (node_room < room) room = node_room;
      }
    } else if (floor_on) {
      free_mb = node_free_mb(cfg.fast_node);
      if (free_mb >= 0) {
        const long spare_mb = free_mb - long(cfg.fast_free_floor_mb);
        const size_t node_room = spare_mb > 0 ? size_t(uint64_t(spare_mb) << 20) / kPageSize : 0;
        if (node_room < room) room = node_room;
      }
    }
    if (dec.promote.size() > room) {
      if (floor_on && free_mb >= 0) {
        const size_t sw_room = cap > used ? size_t(cap - used) : 0;
        const size_t want = std::min(dec.promote.size(), sw_room);
        floor_cut = want > room ? want - room : 0;
      }
      dec.promote.resize(room);
    }
    tot_floor_cut += floor_cut;
    MigrateResult rp = act->migrate(table, dec.promote, Tier::Fast);

    const double attempted_d = double(rd.moved + rd.failed), attempted_p = double(rp.moved + rp.failed);
    // Small batches are dominated by fixed syscall/IPI overhead (a single page took ~3 ms under
    // load), so only batches of >= 64 pages feed the per-page cost estimate.
    if (attempted_d + attempted_p >= 64.0) {
      double per = (rd.ns_per_page * attempted_d + rp.ns_per_page * attempted_p) /
                   (attempted_d + attempted_p);
      if (per > 0.0) mig_ewma = mig_ewma == 0.0 ? per : 0.7 * mig_ewma + 0.3 * per;
    }
    tot_events += cnt.events;
    tot_prom += rp.moved;
    tot_dem += rd.moved;
    tot_fail += rd.failed + rp.failed;
    ++epochs_done;

    rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    const double sampled = double(cnt.fast + cnt.slow);
    std::string extra = policy->metrics_json();
    if (floor_on) {
      char b[96];
      std::snprintf(b, sizeof b, ",\"node_free_mb\":%ld,\"floor_cut\":%zu", free_mb, floor_cut);
      extra += b;
    }
    std::fprintf(mf,
                 "{\"type\":\"epoch\",\"epoch\":%u,\"t_s\":%.3f,\"events\":%llu,"
                 "\"fast_samples\":%llu,\"slow_samples\":%llu,\"fast_share\":%.4f,"
                 "\"dropped\":%llu,\"lost\":%llu,\"touched\":%zu,"
                 "\"promote_req\":%zu,\"promote_done\":%u,\"demote_req\":%zu,\"demote_done\":%u,"
                 "\"failed\":%u,\"fast_used\":%zu,\"ns_per_page\":%.0f,"
                 "\"cpu_user_s\":%.3f,\"cpu_sys_s\":%.3f,"
                 "\"ingest_ms\":%.2f,\"fold_ms\":%.2f,\"policy_ms\":%.2f,\"loop_ms\":%.2f%s}\n",
                 epoch, double(deadline_rel) * 1e-9, (unsigned long long)cnt.events,
                 (unsigned long long)cnt.fast, (unsigned long long)cnt.slow,
                 sampled > 0.0 ? double(cnt.fast) / sampled : 0.0,
                 (unsigned long long)cnt.dropped, (unsigned long long)source->lost(),
                 table.touched().size(), promote_req, rp.moved, demote_req, rd.moved,
                 rd.failed + rp.failed, table.count(Tier::Fast), mig_ewma,
                 cpu_seconds(ru.ru_utime), cpu_seconds(ru.ru_stime), double(ingest_ns) * 1e-6,
                 double(fold_ns) * 1e-6, double(pol_ns) * 1e-6,
                 double(now_ns() - loop_t0) * 1e-6, extra.c_str());
    std::fflush(mf);

    // ---- termination and housekeeping ----
    if (replay) {
      if (source->exhausted()) break;
      continue;
    }
    if (g_stop) break;
    if (cfg.duration_s > 0.0 && double(now_ns() - t0) * 1e-9 >= cfg.duration_s) break;
    if (kill(cfg.pid, 0) != 0 && errno == ESRCH) {
      LOGI("target pid %d exited", int(cfg.pid));
      break;
    }
    if (cfg.range_refresh_epochs && epoch % cfg.range_refresh_epochs == 0) {
      std::string rerr;
      std::vector<Range> now_ranges = read_ranges(cfg.pid, cfg.min_range_mb << 20, &rerr);
      if (!now_ranges.empty() && !(now_ranges == table.range_list())) {
        table.rebuild(now_ranges);
        act->sync_new(table);
        LOGI("ranges changed at epoch %u: now %zu pages", epoch, table.size());
      }
    }
  }

  rusage ru;
  getrusage(RUSAGE_SELF, &ru);
  std::fprintf(mf,
               "{\"type\":\"summary\",\"epochs\":%u,\"events\":%llu,\"promoted\":%llu,"
               "\"demoted\":%llu,\"failed\":%llu,\"lost\":%llu,\"table_bytes\":%zu,"
               "\"cpu_user_s\":%.3f,\"cpu_sys_s\":%.3f,\"wall_s\":%.3f,\"floor_cut\":%llu%s}\n",
               epochs_done, (unsigned long long)tot_events, (unsigned long long)tot_prom,
               (unsigned long long)tot_dem, (unsigned long long)tot_fail,
               (unsigned long long)source->lost(), table.bytes(), cpu_seconds(ru.ru_utime),
               cpu_seconds(ru.ru_stime), double(now_ns() - t0) * 1e-9, (unsigned long long)tot_floor_cut,
               busy_on ? (",\"busy_epochs\":" + std::to_string(tot_busy)).c_str() : "");
  if (mf != stdout) std::fclose(mf);
  return 0;
}

}  // namespace tierd
