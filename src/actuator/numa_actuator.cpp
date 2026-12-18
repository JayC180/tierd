#include "actuator/numa_actuator.h"

#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <thread>
#include <vector>

#include "common/util.h"

namespace tierd {
namespace {

constexpr int kMpolMfMove = 1 << 1;  // MPOL_MF_MOVE

long sys_move_pages(pid_t pid, unsigned long count, void** pages, const int* nodes, int* status,
                    int flags) {
  return syscall(SYS_move_pages, pid, count, pages, nodes, status, flags);
}

}  // namespace

Tier NumaActuator::tier_from_node(int node) const {
  if (node == cfg_.fast_node) return Tier::Fast;
  if (node == cfg_.slow_node) return Tier::Slow;
  return Tier::Unknown;
}

void NumaActuator::query_all(PageTable& table, bool only_unknown) {
  std::vector<void*> addr;
  std::vector<int> status;
  for (const RangeInfo& r : table.ranges()) {
    const size_t pages = size_t((r.end - r.start) >> kPageShift);
    for (size_t off = 0; off < pages; off += cfg_.batch) {
      const size_t n = std::min(cfg_.batch, pages - off);
      if (only_unknown) {
        bool any = false;
        for (size_t k = 0; k < n && !any; ++k)
          any = table.tier_of(r.base + PageIdx(off + k)) == Tier::Unknown;
        if (!any) continue;
      }
      addr.resize(n);
      status.assign(n, 0);
      for (size_t k = 0; k < n; ++k)
        addr[k] = reinterpret_cast<void*>(uintptr_t(r.start + (uint64_t(off + k) << kPageShift)));
      // nodes == nullptr: report the node of each page, move nothing.
      long rc = sys_move_pages(cfg_.pid, n, addr.data(), nullptr, status.data(), 0);
      if (rc < 0) {
        last_errno_ = errno;
        continue;
      }
      for (size_t k = 0; k < n; ++k) {
        table.set_tier(r.base + PageIdx(off + k),
                       status[k] >= 0 ? tier_from_node(status[k]) : Tier::Unknown);
      }
    }
  }
}

bool NumaActuator::attach(PageTable& table, std::string* err) {
  query_all(table, false);
  size_t unknown = table.count(Tier::Unknown);
  LOGI("numa attach: %zu pages: %zu fast(node %d), %zu slow(node %d), %zu unknown", table.size(),
       table.count(Tier::Fast), cfg_.fast_node, table.count(Tier::Slow), cfg_.slow_node, unknown);
  if (table.size() > 0 && unknown == table.size()) {
    *err = std::string("move_pages query failed for every page: ") + std::strerror(last_errno_) +
           " (need root / CAP_SYS_NICE for another pid?)";
    return false;
  }
  return true;
}

void NumaActuator::sync_new(PageTable& table) { query_all(table, true); }

MigrateResult NumaActuator::migrate(PageTable& table, const std::vector<PageIdx>& pages,
                                    Tier dst) {
  MigrateResult res;
  const size_t n = pages.size();
  if (n == 0) return res;
  const int dst_node = dst == Tier::Fast ? cfg_.fast_node : cfg_.slow_node;
  const size_t batch = cfg_.batch;

  std::vector<void*> addr(n);
  std::vector<int> nodes(n, dst_node), status(n, 0);
  for (size_t k = 0; k < n; ++k)
    addr[k] = reinterpret_cast<void*>(uintptr_t(table.vaddr_of(pages[k])));

  const unsigned workers =
      std::max(1u, std::min<unsigned>(cfg_.migrators, unsigned((n + batch - 1) / batch)));
  std::vector<int> worker_errno(workers, 0);
  auto work = [&](unsigned w) {
    // Batches are dealt round-robin to workers; each worker touches disjoint slices.
    for (size_t b = size_t(w) * batch; b < n; b += size_t(workers) * batch) {
      const size_t m = std::min(batch, n - b);
      long rc = sys_move_pages(cfg_.pid, m, &addr[b], &nodes[b], &status[b], kMpolMfMove);
      if (rc < 0) {
        int e = errno;
        worker_errno[w] = e;
        for (size_t k = 0; k < m; ++k) status[b + k] = -e;
      }
    }
  };

  const uint64_t t0 = now_ns();
  std::vector<std::thread> threads;
  for (unsigned w = 1; w < workers; ++w) threads.emplace_back(work, w);
  work(0);
  for (std::thread& t : threads) t.join();
  const uint64_t dt = now_ns() - t0;

  for (size_t k = 0; k < n; ++k) {
    if (status[k] == dst_node) {
      table.set_tier(pages[k], dst);
      table.mark_migrated(pages[k]);
      ++res.moved;
    } else {
      ++res.failed;
    }
  }
  for (int e : worker_errno)
    if (e != 0) {
      last_errno_ = e;
      break;
    }
  res.ns_per_page = double(dt) / double(n);
  return res;
}

}  // namespace tierd
