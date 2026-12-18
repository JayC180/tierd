#include "signals/perf_sampler.h"

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "common/util.h"

namespace tierd {
namespace {

const char* const kPmuDirs[] = {"/sys/bus/event_source/devices/cpu",
                                "/sys/bus/event_source/devices/cpu_core"};

struct Term {
  std::string name;
  uint64_t value = 1;
};

bool parse_terms(const std::string& spec, std::vector<Term>* out, std::string* err) {
  for (const std::string& tok : split(trim(spec), ',')) {
    std::string t = trim(tok);
    if (t.empty()) continue;
    Term term;
    size_t eq = t.find('=');
    if (eq == std::string::npos) {
      term.name = t;
    } else {
      term.name = trim(t.substr(0, eq));
      const char* s = t.c_str() + eq + 1;
      char* end = nullptr;
      term.value = std::strtoull(s, &end, 0);
      if (end == s) {
        *err = "bad value in PMU term '" + t + "'";
        return false;
      }
    }
    out->push_back(term);
  }
  return true;
}

// Places term.value into attr->configN according to /sys/.../format/<term>,
// e.g. "config:0-7" or "config1:0-15" or "config:0-7,32-35".
bool set_format_term(const std::string& pmu_dir, const Term& term, perf_event_attr* attr,
                     std::string* err) {
  std::string f;
  if (!read_file(pmu_dir + "/format/" + term.name, &f)) {
    *err = "unknown PMU term '" + term.name + "' (no " + pmu_dir + "/format/" + term.name + ")";
    return false;
  }
  f = trim(f);
  size_t colon = f.find(':');
  if (colon == std::string::npos) {
    *err = "bad format file for term '" + term.name + "': " + f;
    return false;
  }
  std::string field = f.substr(0, colon);
  __u64* dst = nullptr;  // kernel type: unsigned long long, not uint64_t (unsigned long)
  if (field == "config") dst = &attr->config;
  else if (field == "config1") dst = &attr->config1;
  else if (field == "config2") dst = &attr->config2;
  if (!dst) {
    *err = "unsupported format field '" + field + "' for term '" + term.name + "'";
    return false;
  }
  int consumed = 0;
  for (const std::string& part : split(f.substr(colon + 1), ',')) {
    int lo = 0, hi = 0;
    if (std::sscanf(part.c_str(), "%d-%d", &lo, &hi) != 2) {
      if (std::sscanf(part.c_str(), "%d", &lo) != 1) {
        *err = "bad bit range '" + part + "' for term '" + term.name + "'";
        return false;
      }
      hi = lo;
    }
    int width = hi - lo + 1;
    uint64_t mask = width >= 64 ? ~uint64_t(0) : ((uint64_t(1) << width) - 1);
    *dst |= ((term.value >> consumed) & mask) << lo;
    consumed += width;
  }
  return true;
}

// `spec` is either an alias under <pmu>/events/ (no '=') or a term list.
// For loads, a "ldlat" term is overridden with `ldlat`.
bool resolve_event(const std::string& spec, bool is_load, uint32_t ldlat, perf_event_attr* attr,
                   std::string* err) {
  std::string pmu_dir, type_str;
  for (const char* d : kPmuDirs) {
    if (read_file(std::string(d) + "/type", &type_str)) {
      pmu_dir = d;
      break;
    }
  }
  if (pmu_dir.empty()) {
    *err = "no core PMU under /sys/bus/event_source/devices (cpu / cpu_core)";
    return false;
  }
  std::memset(attr, 0, sizeof *attr);
  attr->size = sizeof *attr;
  attr->type = uint32_t(std::strtoul(type_str.c_str(), nullptr, 10));

  std::string terms = spec;
  if (spec.find('=') == std::string::npos) {
    if (!read_file(pmu_dir + "/events/" + spec, &terms)) {
      *err = "event alias '" + spec + "' not found in " + pmu_dir + "/events (no PEBS mem events? VM?)";
      return false;
    }
  }
  std::vector<Term> parsed;
  if (!parse_terms(terms, &parsed, err)) return false;
  for (Term& t : parsed) {
    if (is_load && t.name == "ldlat") t.value = ldlat;
  }
  for (const Term& t : parsed) {
    if (!set_format_term(pmu_dir, t, attr, err)) return false;
  }
  return true;
}

inline void ring_copy(const char* data, uint64_t mask, uint64_t pos, void* dst, size_t n) {
  size_t off = size_t(pos & mask);
  size_t first = std::min(n, size_t(mask + 1) - off);
  std::memcpy(dst, data + off, first);
  if (first < n) std::memcpy(static_cast<char*>(dst) + first, data, n - first);
}

struct SamplePayload {  // sample_type = TID | TIME | ADDR | WEIGHT, in kernel order
  uint32_t pid, tid;
  uint64_t time;
  uint64_t addr;
  uint64_t weight;
};
static_assert(sizeof(SamplePayload) == 32, "unexpected sample layout");

}  // namespace

PerfSampler::~PerfSampler() {
  for (Ring& r : rings_) {
    if (r.base) munmap(r.base, r.map_len);
    if (r.fd >= 0) close(r.fd);
  }
}

bool PerfSampler::open_one(int cpu, const perf_event_attr& proto, bool is_store, std::string* err) {
  perf_event_attr a = proto;
  a.sample_period = cfg_.period;
  a.sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_ADDR | PERF_SAMPLE_WEIGHT;
  a.precise_ip = 2;
  a.exclude_kernel = 1;
  a.exclude_hv = 1;
  a.disabled = 1;

  int fd = int(syscall(SYS_perf_event_open, &a, pid_t(-1), cpu, -1, PERF_FLAG_FD_CLOEXEC));
  if (fd < 0) {
    *err = std::string("perf_event_open(cpu=") + std::to_string(cpu) + ") failed: " +
           std::strerror(errno) +
           " (need root or perf_event_paranoid<=0; PEBS needs bare metal)";
    return false;
  }
  Ring r;
  r.fd = fd;
  r.is_store = is_store;
  r.data_size = size_t(page_size_) << cfg_.ring_log2;
  r.map_len = size_t(page_size_) + r.data_size;
  r.base = mmap(nullptr, r.map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (r.base == MAP_FAILED) {
    *err = std::string("mmap of perf ring failed: ") + std::strerror(errno);
    close(fd);
    return false;
  }
  if (ioctl(fd, PERF_EVENT_IOC_ENABLE, 0) != 0) {
    *err = std::string("PERF_EVENT_IOC_ENABLE failed: ") + std::strerror(errno);
    munmap(r.base, r.map_len);
    close(fd);
    return false;
  }
  rings_.push_back(r);
  return true;
}

bool PerfSampler::open(std::string* err) {
  long ps = sysconf(_SC_PAGESIZE);
  page_size_ = ps > 0 ? uint64_t(ps) : 4096;
  if (cfg_.cpus.empty()) {
    *err = "PerfSampler: empty cpu list";
    return false;
  }
  perf_event_attr load_attr;
  if (!resolve_event(cfg_.load_event.empty() ? std::string("mem-loads") : cfg_.load_event, true,
                     cfg_.ldlat, &load_attr, err))
    return false;
  for (int cpu : cfg_.cpus) {
    if (!open_one(cpu, load_attr, false, err)) return false;
  }
  if (cfg_.stores) {
    perf_event_attr store_attr;
    if (!resolve_event("mem-stores", false, 0, &store_attr, err)) return false;
    for (int cpu : cfg_.cpus) {
      if (!open_one(cpu, store_attr, true, err)) return false;
    }
  }
  return true;
}

void PerfSampler::poll(uint64_t now_ns, std::vector<AccessEvent>& out) {
  (void)now_ns;
  for (Ring& r : rings_) drain(r, out);
}

void PerfSampler::drain(Ring& r, std::vector<AccessEvent>& out) {
  auto* mp = static_cast<perf_event_mmap_page*>(r.base);
  const char* data = static_cast<const char*>(r.base) + page_size_;
  const uint64_t mask = r.data_size - 1;  // data_size is a power of two
  uint64_t head = __atomic_load_n(&mp->data_head, __ATOMIC_ACQUIRE);
  uint64_t tail = mp->data_tail;
  const pid_t tgid = cfg_.tgid;

  while (tail < head) {
    perf_event_header hdr;
    ring_copy(data, mask, tail, &hdr, sizeof hdr);
    if (hdr.size < sizeof hdr || hdr.size > head - tail) break;  // corrupt or partial record

    const size_t payload = hdr.size - sizeof hdr;
    if (hdr.type == PERF_RECORD_SAMPLE) {
      if (payload >= sizeof(SamplePayload)) {
        SamplePayload s;
        ring_copy(data, mask, tail + sizeof hdr, &s, sizeof s);
        if (pid_t(s.pid) == tgid && s.addr != 0 && s.addr < (uint64_t(1) << 47)) {
          AccessEvent ev;
          ev.t_ns = 0;  // stamped by the runner
          ev.vaddr = s.addr;
          if (r.is_store) {
            ev.kind = AccessKind::Store;
            ev.weight = cfg_.store_weight;
          } else {
            ev.kind = AccessKind::Load;
            uint64_t w = s.weight ? s.weight : 1;
            ev.weight = w > 0xFFFFFFFFull ? 0xFFFFFFFFu : uint32_t(w);
          }
          out.push_back(ev);
        }
      }
    } else if (hdr.type == PERF_RECORD_LOST) {
      if (payload >= 16) {
        uint64_t lost = 0;
        ring_copy(data, mask, tail + sizeof hdr + 8, &lost, sizeof lost);
        lost_ += lost;
      }
    } else if (hdr.type == PERF_RECORD_THROTTLE) {
      ++throttled_;
    }
    tail += hdr.size;
  }
  __atomic_store_n(&mp->data_tail, tail, __ATOMIC_RELEASE);
}

}  // namespace tierd
