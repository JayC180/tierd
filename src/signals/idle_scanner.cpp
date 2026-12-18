#include "signals/idle_scanner.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <utility>

#include "common/util.h"

namespace tierd {
namespace {

constexpr size_t kChunkPages = 4096;      // pagemap entries per pread
constexpr uint64_t kRunGapWords = 16;     // coalesce idle-bitmap words closer than this
constexpr uint64_t kRunMaxWords = 4096;   // 32 KiB per bitmap read

size_t pages_left_in_range(const PageTable& t, PageIdx idx) {
  for (const RangeInfo& r : t.ranges()) {
    size_t pages = size_t((r.end - r.start) >> kPageShift);
    if (idx >= r.base && size_t(idx) < size_t(r.base) + pages) return size_t(r.base) + pages - idx;
  }
  return 0;
}

}  // namespace

IdleScanner::IdleScanner(pid_t pid, const PageTable* table, uint64_t interval_ns, double frac)
    : pid_(pid), table_(table), interval_ns_(interval_ns), frac_(frac) {
  if (frac_ <= 0.0 || frac_ > 1.0) frac_ = 1.0;
  warmup_sweeps_ = frac_ >= 1.0 ? 1 : uint64_t(std::ceil(1.0 / frac_));
}

IdleScanner::~IdleScanner() {
  if (pagemap_fd_ >= 0) close(pagemap_fd_);
  if (idle_fd_ >= 0) close(idle_fd_);
}

bool IdleScanner::open(std::string* err) {
  std::string pm = "/proc/" + std::to_string(pid_) + "/pagemap";
  pagemap_fd_ = ::open(pm.c_str(), O_RDONLY | O_CLOEXEC);
  if (pagemap_fd_ < 0) {
    *err = "open " + pm + ": " + std::strerror(errno) + " (need root for PFNs)";
    return false;
  }
  idle_fd_ = ::open("/sys/kernel/mm/page_idle/bitmap", O_RDWR | O_CLOEXEC);
  if (idle_fd_ < 0) {
    *err = std::string("open /sys/kernel/mm/page_idle/bitmap: ") + std::strerror(errno) +
           " (CONFIG_IDLE_PAGE_TRACKING missing, or not root)";
    return false;
  }
  return true;
}

void IdleScanner::poll(uint64_t now_ns, std::vector<AccessEvent>& out) {
  if (swept_once_ && now_ns - last_sweep_ns_ < interval_ns_) return;
  sweep(now_ns, out);
  swept_once_ = true;
  last_sweep_ns_ = now_ns;
}

void IdleScanner::sweep(uint64_t now_ns, std::vector<AccessEvent>& out) {
  const size_t N = table_->size();
  if (N == 0) return;
  size_t todo = frac_ >= 1.0 ? N : std::max<size_t>(1, size_t(double(N) * frac_));
  const bool emit = sweeps_done_ >= warmup_sweeps_;
  PageIdx idx = size_t(cursor_) >= N ? 0 : cursor_;

  std::vector<uint64_t> ents, rd, wr;
  std::vector<std::pair<uint64_t, uint32_t>> pf;  // (pfn, page offset within chunk)

  while (todo > 0) {
    size_t in_range = pages_left_in_range(*table_, idx);
    if (in_range == 0) break;
    size_t n = std::min({todo, kChunkPages, in_range});
    uint64_t va = table_->vaddr_of(idx);

    ents.resize(n);
    ssize_t got = pread(pagemap_fd_, ents.data(), n * sizeof(uint64_t),
                        off_t((va >> kPageShift) * sizeof(uint64_t)));
    if (got != ssize_t(n * sizeof(uint64_t))) {
      ++errors_;
    } else {
      pf.clear();
      for (size_t k = 0; k < n; ++k) {
        uint64_t e = ents[k];
        bool present = (e >> 63) & 1, swapped = (e >> 62) & 1;
        uint64_t pfn = e & ((uint64_t(1) << 55) - 1);
        if (present && !swapped && pfn != 0) pf.emplace_back(pfn, uint32_t(k));
      }
      std::sort(pf.begin(), pf.end());

      size_t j = 0;
      while (j < pf.size()) {
        // Build a run of nearby bitmap words.
        uint64_t w_first = pf[j].first >> 6;
        size_t j_end = j + 1;
        uint64_t w_last = w_first;
        while (j_end < pf.size()) {
          uint64_t w = pf[j_end].first >> 6;
          if (w - w_last > kRunGapWords || w - w_first >= kRunMaxWords) break;
          w_last = w;
          ++j_end;
        }
        size_t nwords = size_t(w_last - w_first + 1);
        rd.assign(nwords, 0);
        wr.assign(nwords, 0);
        ssize_t r = pread(idle_fd_, rd.data(), nwords * sizeof(uint64_t),
                          off_t(w_first * sizeof(uint64_t)));
        if (r != ssize_t(nwords * sizeof(uint64_t))) {
          ++errors_;
        } else {
          for (size_t q = j; q < j_end; ++q) {
            uint64_t pfn = pf[q].first;
            size_t wi = size_t((pfn >> 6) - w_first);
            unsigned bit = unsigned(pfn & 63);
            wr[wi] |= uint64_t(1) << bit;
            bool idle = (rd[wi] >> bit) & 1;
            if (!idle && emit) {
              AccessEvent ev;
              ev.t_ns = now_ns;
              ev.vaddr = va + (uint64_t(pf[q].second) << kPageShift);
              ev.weight = 1;
              ev.kind = AccessKind::IdleBit;
              out.push_back(ev);
            }
          }
          // Re-arm: writing a 1 sets the idle flag (and clears the PTE accessed bit); 0 is ignored.
          if (pwrite(idle_fd_, wr.data(), nwords * sizeof(uint64_t),
                     off_t(w_first * sizeof(uint64_t))) != ssize_t(nwords * sizeof(uint64_t)))
            ++errors_;
        }
        j = j_end;
      }
    }
    idx += PageIdx(n);
    todo -= n;
    if (size_t(idx) >= N) idx = 0;
  }
  cursor_ = idx;
  ++sweeps_done_;
}

}  // namespace tierd
