// memlat: dependent-load (pointer-chase) latency for a range of buffer sizes.
//
// Each buffer is a random cyclic chain of 64-byte cache lines (Sattolo's algorithm), so every load
// depends on the previous one and hardware prefetchers cannot help: the time per load is the access
// latency of whatever level holds the buffer (L1/L2/L3/DRAM), including TLB misses with the system's
// page size (4 KB with THP off, as in the experiments).
// Placement is set from outside, e.g.
//   numactl --physcpubind=0 --membind=1 build/memlat 16 256 1024 65536 1048576
// Sizes are in KB. Output: one line per size, "size_kb=... ns_per_load=... loads=...".
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#define LINE 64

static double now_s(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}

static uint64_t rng_state = 88172645463325252ULL;
static uint64_t rng(void) {  // xorshift64
  rng_state ^= rng_state << 13;
  rng_state ^= rng_state >> 7;
  rng_state ^= rng_state << 17;
  return rng_state;
}

static double measure(size_t size_kb, uint64_t min_loads) {
  size_t bytes = size_kb * 1024, n = bytes / LINE;
  if (n < 2) return -1;
  char *buf = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (buf == MAP_FAILED) { perror("mmap"); return -1; }
  memset(buf, 0, bytes);  // fault every page in now, on the node numactl chose

  // Sattolo: a random permutation that is a single cycle through all n lines.
  uint32_t *perm = malloc(n * sizeof *perm);
  if (!perm) { perror("malloc"); munmap(buf, bytes); return -1; }
  for (size_t i = 0; i < n; i++) perm[i] = (uint32_t)i;
  for (size_t i = n - 1; i > 0; i--) {
    size_t j = rng() % i;
    uint32_t t = perm[i]; perm[i] = perm[j]; perm[j] = t;
  }
  for (size_t i = 0; i < n; i++)
    *(char **)(buf + (size_t)perm[i] * LINE) = buf + (size_t)perm[(i + 1) % n] * LINE;
  free(perm);

  // Warm up one full cycle (caps at 4M loads), then time at least min_loads loads.
  char *p = buf;
  uint64_t warm = n < 4000000 ? n : 4000000;
  for (uint64_t i = 0; i < warm; i++) p = *(char **)p;
  uint64_t loads = min_loads > n ? min_loads : n;
  double t0 = now_s();
  for (uint64_t i = 0; i < loads; i++) p = *(char **)p;
  double dt = now_s() - t0;
  if (p == NULL) printf("unreachable\n");  // keeps the chain live
  munmap(buf, bytes);
  printf("size_kb=%zu ns_per_load=%.2f loads=%llu\n", size_kb, dt * 1e9 / loads,
         (unsigned long long)loads);
  fflush(stdout);
  return dt * 1e9 / loads;
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: memlat SIZE_KB... (env MEMLAT_LOADS=min loads per size, default 20000000)\n");
    return 1;
  }
  const char *e = getenv("MEMLAT_LOADS");
  uint64_t min_loads = e ? strtoull(e, NULL, 10) : 20000000ULL;
  for (int i = 1; i < argc; i++) {
    size_t kb = strtoull(argv[i], NULL, 10);
    if (kb == 0 || measure(kb, min_loads) < 0) { fprintf(stderr, "failed at size %s KB\n", argv[i]); return 1; }
  }
  return 0;
}
