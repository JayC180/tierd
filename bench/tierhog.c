// tierhog: balloon that pins most of one NUMA node's memory so only a chosen amount stays free.
// Caps the "fast tier" (node 0) physically for every arm, including the stock-kernel baselines.
//
//   tierhog --node 0 --leave-mb 8192          # leave 8 GiB free on node 0
//   tierhog --node 0 --leave-mb 8192 --hugetlb  # same, with the node's huge-page pool (see hog_hugetlb)
//   (prints "HOGGING node=0 free_mb=<n>" once done; hold until SIGTERM/SIGINT)
//
// Allocates 64 MiB chunks, binds them to the node with mbind(MPOL_BIND) via raw syscall (no
// libnuma), touches them, and re-reads the node's MemFree from sysfs until it reaches the target.
#define _GNU_SOURCE
#include <getopt.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MPOL_BIND 2
#define MPOL_MF_STRICT (1 << 0)

static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

static long node_free_mb(int node) {
  char path[128], line[256];
  snprintf(path, sizeof path, "/sys/devices/system/node/node%d/meminfo", node);
  FILE* f = fopen(path, "r");
  if (!f) return -1;
  long kb = -1;
  while (fgets(line, sizeof line, f)) {
    int n;
    long v;
    if (sscanf(line, "Node %d MemFree: %ld kB", &n, &v) == 2) {
      kb = v;
      break;
    }
  }
  fclose(f);
  return kb < 0 ? -1 : kb / 1024;
}

// --hugetlb: reserve the node's 2 MiB huge-page pool instead of mlocked anonymous memory. Pool pages are
// off the LRU, so kswapd still sees only reclaimable/demotable pages on the node. With an mlocked balloon
// (and no swap) kswapd fails 16 times in a row and the kernel marks the node unreclaimable for good
// (zoneinfo node_unreclaimable: 1): no kswapd, so no demotion, so the kernel tiering mode cannot promote.
static const char* hp_path(int node, char* buf, size_t n) {
  snprintf(buf, n, "/sys/devices/system/node/node%d/hugepages/hugepages-2048kB/nr_hugepages", node);
  return buf;
}
static long hp_get(int node) {
  char p[160];
  FILE* f = fopen(hp_path(node, p, sizeof p), "r");
  if (!f) return -1;
  long v = -1;
  if (fscanf(f, "%ld", &v) != 1) v = -1;
  fclose(f);
  return v;
}
static int hp_set(int node, long v) {
  char p[160];
  FILE* f = fopen(hp_path(node, p, sizeof p), "w");
  if (!f) return -1;
  int ok = fprintf(f, "%ld\n", v) > 0;
  return (fclose(f) == 0 && ok) ? 0 : -1;
}
static int hog_hugetlb(int node, long leave_mb) {
  long base = hp_get(node);
  if (base < 0) {
    fprintf(stderr, "cannot read huge-page pool of node %d (need root)\n", node);
    return 1;
  }
  long freemb = node_free_mb(node), cur = base;
  for (int tries = 0; !stop && freemb - leave_mb >= 2 && tries < 50; tries++) {
    if (hp_set(node, cur + (freemb - leave_mb) / 2) != 0) {
      perror("nr_hugepages");
      break;
    }
    long got = hp_get(node), nf = node_free_mb(node);
    if (got <= cur) break;  // the kernel cannot allocate more huge pages on this node
    cur = got;
    freemb = nf;
  }
  printf("HOGGING node=%d free_mb=%ld hugetlb_pages=%ld\n", node, freemb, cur - base);
  fflush(stdout);
  while (!stop) pause();
  hp_set(node, base);  // give the pages back
  return 0;
}

// node_unreclaimable flag of `node` from /proc/zoneinfo (first zone block of the node that prints it).
static int node_unreclaimable(int node) {
  FILE* f = fopen("/proc/zoneinfo", "r");
  if (!f) return -1;
  char line[256];
  int cur = -1, v = -1;
  while (fgets(line, sizeof line, f)) {
    int n;
    if (sscanf(line, "Node %d,", &n) == 1) cur = n;
    else if (cur == node && sscanf(line, " node_unreclaimable: %d", &v) == 1) break;
  }
  fclose(f);
  return v;
}

// --revive: clear a sticky node_unreclaimable flag. kswapd stops for good after 16 failed reclaims
// (e.g. while demotion was off and swap is off) and only a reclaim that makes progress resets it. Allocate
// unlocked memory bound to the node past its free space: the allocator falls into direct reclaim on that
// node, which (with demotion_enabled=1) demotes pages and so makes progress. Frees everything on exit.
static int revive(int node) {
  int before = node_unreclaimable(node);
  if (before == 0) {
    printf("REVIVE node=%d already reclaimable\n", node);
    return 0;
  }
  const size_t chunk = (size_t)64 << 20;
  unsigned long nodemask = 1ul << node;
  long limit_mb = node_free_mb(node) + 2048, done_mb = 0;
  int now = before;
  while (!stop && now != 0 && done_mb < limit_mb) {
    void* p = mmap(NULL, chunk, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) break;
    madvise(p, chunk, MADV_NOHUGEPAGE);
    if (syscall(SYS_mbind, p, chunk, MPOL_BIND, &nodemask, sizeof(nodemask) * 8 + 1, 0) != 0) break;
    memset(p, 0x5A, chunk);  // never unmapped here: process exit frees it all
    done_mb += 64;
    now = node_unreclaimable(node);
  }
  printf("REVIVE node=%d node_unreclaimable %d -> %d after %ld MB\n", node, before, now, done_mb);
  return now == 0 ? 0 : 1;
}

int main(int argc, char** argv) {
  int node = 0, hugetlb = 0, rev = 0;
  long leave_mb = 0;
  static struct option opts[] = {{"node", 1, 0, 'n'},    {"leave-mb", 1, 0, 'l'},
                                 {"hugetlb", 0, 0, 'h'}, {"revive", 0, 0, 'r'},
                                 {0, 0, 0, 0}};
  int c;
  while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
    if (c == 'n') node = atoi(optarg);
    else if (c == 'l') leave_mb = atol(optarg);
    else if (c == 'h') hugetlb = 1;
    else if (c == 'r') rev = 1;
    else return 2;
  }
  if (rev) return revive(node);
  if (node < 0 || node >= 64) {
    fprintf(stderr, "node must be 0..63\n");
    return 2;
  }
  signal(SIGINT, on_sig);
  signal(SIGTERM, on_sig);
  if (hugetlb) return hog_hugetlb(node, leave_mb);

  const size_t chunk = (size_t)64 << 20;
  unsigned long nodemask = 1ul << node;
  long freemb = node_free_mb(node);
  if (freemb < 0) {
    fprintf(stderr, "cannot read free memory of node %d\n", node);
    return 1;
  }
  while (!stop && freemb > leave_mb) {
    size_t want = chunk;
    long excess_mb = freemb - leave_mb;
    if ((long)(want >> 20) > excess_mb) want = (size_t)excess_mb << 20;
    if (want < ((size_t)1 << 20)) break;  // within 1 MiB of target

    void* p = mmap(NULL, want, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
      perror("mmap");
      return 1;
    }
    madvise(p, want, MADV_NOHUGEPAGE);
    if (syscall(SYS_mbind, p, want, MPOL_BIND, &nodemask, sizeof(nodemask) * 8 + 1,
                MPOL_MF_STRICT) != 0) {
      perror("mbind");
      return 1;
    }
    memset(p, 0xA5, want);  // touch: allocate the pages on `node`
    mlock(p, want);         // best effort; keeps them from being reclaimed
    freemb = node_free_mb(node);
  }
  printf("HOGGING node=%d free_mb=%ld\n", node, freemb);
  fflush(stdout);
  while (!stop) pause();
  return 0;
}
