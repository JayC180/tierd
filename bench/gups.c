// gups: random-update microbenchmark with a hot set that can move over time.
//
//   gups --size-gb 32 --hot-gb 4 --hot-frac 0.9 --threads 16 --duration 300
//        --shift-s 60 [--start-file /tmp/go] [--start-delay 5] [--seed 1]
//
// A fraction --hot-frac of updates goes to a contiguous hot window of --hot-gb; the rest are
// uniform over the whole table. Every --shift-s seconds the window jumps to a new
// pseudo-random page-aligned position (0 = never moves). Pages are 4 KB (THP disabled via madvise).
//
// stdout: "READY pid=<pid> pages=<n>" after initialisation, then one JSON line per second and a
// final summary. Throughput is the metric; run under taskset/numactl as needed.
//
// Server mode (opt-in, --schedule): open-loop requests instead of updating flat out, to simulate a server whose
// load changes over time (idle, bursts, ramps). --schedule "DUR:RATE[s],DUR:RATE[s],..." gives segments of DUR
// seconds with RATE million updates/s offered in total (0 = idle); a trailing 's' moves the hot window at the start
// of that segment (new content / tenant). Requests of --req-updates updates (default 16) arrive per thread as a
// Poisson process. Latency = completion - scheduled arrival, so it includes queueing when the server falls behind.
// --duration is the sum of the segments. Extra output at the end: one "lat_sec" line per second, one "seg" line
// per segment (completed M updates/s, p50/p99/p99.9/max latency in us) and one "lat_total" line.
#define _GNU_SOURCE
#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
  _Atomic uint64_t ops;
  char pad[56];
} counter_t;

static struct {
  double size_gb, hot_gb, hot_frac, duration, shift_s, start_delay;
  int threads;
  uint64_t seed;
  const char* start_file;
} G = {8.0, 1.0, 0.9, 60.0, 0.0, 0.0, 4, 1, NULL};

static uint64_t* table;
static size_t nelem, hot_elems;
static counter_t* counters;
static double t_start;

// ---- server mode (--schedule) ----
#define MAXSEG 512
#define NB 512  // log histogram: 8 sub-buckets per power of two of the latency in ns
static struct { double t0, dur, rate; uint64_t hot; } SEG[MAXSEG];
static int nseg, req_updates = 16, nsec;
static const char* sched;
static double lam_scale;   // requests/s per thread per (M updates/s offered)
static uint32_t** hist;    // per thread: nsec x NB
static uint64_t** sops;    // per thread: updates completed per second

static int parse_schedule(const char* spec) {
  double t = 0;
  uint64_t hot = 0;
  const char* p = spec;
  while (*p) {
    char* e;
    double dur = strtod(p, &e);
    if (e == p || *e != ':' || dur <= 0) return -1;
    p = e + 1;
    double rate = strtod(p, &e);
    if (e == p || rate < 0) return -1;
    p = e;
    if (*p == 's') { hot++; p++; }
    if (nseg >= MAXSEG) return -1;
    SEG[nseg].t0 = t; SEG[nseg].dur = dur; SEG[nseg].rate = rate; SEG[nseg].hot = hot;
    nseg++;
    t += dur;
    if (*p == ',') p++;
    else if (*p) return -1;
  }
  return nseg > 0 ? 0 : -1;
}

static inline int lbucket(uint64_t ns) {
  if (ns < 8) return (int)ns;
  int b = 63 - __builtin_clzll(ns);
  int idx = b * 8 + (int)((ns >> (b - 3)) & 7);
  return idx < NB ? idx : NB - 1;
}
static double bucket_us(int idx) {  // middle of the bucket, in microseconds
  if (idx < 8) return idx * 1e-3;
  int b = idx / 8, sub = idx % 8;
  return ldexp(8.0 + sub + 0.5, b - 3) * 1e-3;
}
static double hist_pct(const uint64_t* h, uint64_t n, double p) {
  if (n == 0) return 0;
  uint64_t want = (uint64_t)ceil(p * (double)n), c = 0;
  if (want < 1) want = 1;
  for (int i = 0; i < NB; i++) {
    c += h[i];
    if (c >= want) return bucket_us(i);
  }
  return bucket_us(NB - 1);
}
static double hist_max(const uint64_t* h) {
  for (int i = NB - 1; i >= 0; i--)
    if (h[i]) return bucket_us(i);
  return 0;
}

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static inline uint64_t xorshift(uint64_t* s) {
  uint64_t x = *s;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  return *s = x;
}

static uint64_t splitmix(uint64_t x) {
  x += 0x9e3779b97f4a7c15ull;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}

// First element of the hot window in shift phase `idx`; 512 elements = one 4 KB page.
static size_t hot_start(uint64_t idx) {
  size_t span = nelem - hot_elems + 1;
  return (size_t)(splitmix(G.seed ^ (idx * 0x2545F4914F6CDD1Dull)) % span) & ~(size_t)511;
}

static void* init_worker(void* arg) {
  int id = (int)(intptr_t)arg;
  size_t per = nelem / (size_t)G.threads;
  size_t lo = per * (size_t)id, hi = (id == G.threads - 1) ? nelem : lo + per;
  for (size_t i = lo; i < hi; i++) table[i] = i;
  return NULL;
}

static void* worker(void* arg) {
  int id = (int)(intptr_t)arg;
  uint64_t s = splitmix(G.seed + 1000 + (uint64_t)id) | 1;
  const uint64_t hot_thr = (uint64_t)(G.hot_frac * 4294967296.0);
  uint64_t local = 0;
  size_t hs = hot_start(0);
  for (;;) {
    double t = now_s() - t_start;
    if (t >= G.duration) break;
    if (G.shift_s > 0) hs = hot_start((uint64_t)(t / G.shift_s));
    for (int k = 0; k < 1024; k++) {
      uint64_t r = xorshift(&s), r2 = xorshift(&s);
      size_t idx = ((r & 0xFFFFFFFFull) < hot_thr) ? hs + (size_t)(r2 % hot_elems)
                                                   : (size_t)(r2 % nelem);
      table[idx] ^= r;
    }
    local += 1024;
    atomic_store_explicit(&counters[id].ops, local, memory_order_relaxed);
  }
  return NULL;
}

// Next Poisson arrival after time a (memoryless: restart at segment ends; idle segments are skipped).
static double next_arrival(uint64_t* s, double a, int* sg) {
  for (;;) {
    while (*sg < nseg && a >= SEG[*sg].t0 + SEG[*sg].dur) (*sg)++;
    if (*sg >= nseg) return 1e18;
    double end = SEG[*sg].t0 + SEG[*sg].dur;
    if (SEG[*sg].rate <= 0) { a = end; continue; }
    double u = ((double)(xorshift(s) >> 11) + 1.0) * (1.0 / 9007199254740992.0);  // (0,1]
    double na = a - log(u) / (SEG[*sg].rate * lam_scale);
    if (na < end) return na;
    a = end;
  }
}

static void* server_worker(void* arg) {
  int id = (int)(intptr_t)arg;
  uint64_t s = splitmix(G.seed + 1000 + (uint64_t)id) | 1;
  const uint64_t hot_thr = (uint64_t)(G.hot_frac * 4294967296.0);
  uint32_t* H = hist[id];
  uint64_t* O = sops[id];
  uint64_t local = 0;
  int sg = 0;
  double a = next_arrival(&s, 0.0, &sg);
  while (a < G.duration) {
    double now = now_s() - t_start;
    if (now < a) {
      if (a - now > 200e-6) {  // idle: sleep until shortly before the arrival, then spin
        double tt = t_start + a - 100e-6;
        struct timespec ts = {(time_t)tt, (long)((tt - (double)(time_t)tt) * 1e9)};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
      }
      continue;
    }
    size_t hs = hot_start(SEG[sg].hot);
    for (int k = 0; k < req_updates; k++) {
      uint64_t r = xorshift(&s), r2 = xorshift(&s);
      size_t idx = ((r & 0xFFFFFFFFull) < hot_thr) ? hs + (size_t)(r2 % hot_elems) : (size_t)(r2 % nelem);
      table[idx] ^= r;
    }
    double done = now_s() - t_start;
    int sec = (int)done;
    if (sec >= nsec) sec = nsec - 1;
    H[(size_t)sec * NB + lbucket((uint64_t)((done - a) * 1e9))]++;
    O[sec] += (uint64_t)req_updates;
    local += (uint64_t)req_updates;
    atomic_store_explicit(&counters[id].ops, local, memory_order_relaxed);
    a = next_arrival(&s, a, &sg);
  }
  return NULL;
}

static void merge_secs(uint64_t* h, uint64_t* ups, int s0, int s1) {
  for (int sec = s0; sec < s1 && sec < nsec; sec++)
    for (int i = 0; i < G.threads; i++) {
      *ups += sops[i][sec];
      for (int b = 0; b < NB; b++) h[b] += hist[i][(size_t)sec * NB + b];
    }
}

// After the run: per-second, per-segment and total latency/throughput lines.
static void server_report(void) {
  uint64_t* h = calloc(NB, sizeof(uint64_t));
  for (int sec = 0; sec < nsec; sec++) {
    uint64_t ups = 0, n = 0;
    memset(h, 0, NB * sizeof(uint64_t));
    merge_secs(h, &ups, sec, sec + 1);
    for (int b = 0; b < NB; b++) n += h[b];
    printf("{\"type\":\"lat_sec\",\"t\":%d,\"done_ups\":%llu,\"reqs\":%llu,\"p50_us\":%.2f,\"p99_us\":%.2f,"
           "\"p999_us\":%.2f,\"max_us\":%.1f}\n", sec, (unsigned long long)ups, (unsigned long long)n,
           hist_pct(h, n, 0.5), hist_pct(h, n, 0.99), hist_pct(h, n, 0.999), hist_max(h));
  }
  for (int g = 0; g < nseg; g++) {
    uint64_t ups = 0, n = 0;
    int s0 = (int)ceil(SEG[g].t0), s1 = (int)floor(SEG[g].t0 + SEG[g].dur);  // whole seconds inside the segment
    memset(h, 0, NB * sizeof(uint64_t));
    merge_secs(h, &ups, s0, s1);
    for (int b = 0; b < NB; b++) n += h[b];
    double secs = s1 > s0 ? (double)(s1 - s0) : 1.0;
    printf("{\"type\":\"seg\",\"i\":%d,\"t0\":%.1f,\"dur\":%.1f,\"rate_mups\":%.2f,\"hot\":%llu,\"done_mups\":%.3f,"
           "\"p50_us\":%.2f,\"p99_us\":%.2f,\"p999_us\":%.2f,\"max_us\":%.1f}\n", g, SEG[g].t0, SEG[g].dur,
           SEG[g].rate, (unsigned long long)SEG[g].hot, (double)ups / secs * 1e-6, hist_pct(h, n, 0.5),
           hist_pct(h, n, 0.99), hist_pct(h, n, 0.999), hist_max(h));
  }
  uint64_t ups = 0, n = 0;
  memset(h, 0, NB * sizeof(uint64_t));
  merge_secs(h, &ups, 0, nsec);
  for (int b = 0; b < NB; b++) n += h[b];
  printf("{\"type\":\"lat_total\",\"reqs\":%llu,\"p50_us\":%.2f,\"p99_us\":%.2f,\"p999_us\":%.2f,\"max_us\":%.1f}\n",
         (unsigned long long)n, hist_pct(h, n, 0.5), hist_pct(h, n, 0.99), hist_pct(h, n, 0.999), hist_max(h));
  free(h);
}

static uint64_t total_ops(void) {
  uint64_t sum = 0;
  for (int i = 0; i < G.threads; i++)
    sum += atomic_load_explicit(&counters[i].ops, memory_order_relaxed);
  return sum;
}

int main(int argc, char** argv) {
  static struct option opts[] = {{"size-gb", 1, 0, 's'},    {"hot-gb", 1, 0, 'h'},
                                 {"hot-frac", 1, 0, 'f'},   {"threads", 1, 0, 't'},
                                 {"duration", 1, 0, 'd'},   {"shift-s", 1, 0, 'S'},
                                 {"seed", 1, 0, 'r'},       {"start-file", 1, 0, 'F'},
                                 {"start-delay", 1, 0, 'D'}, {"schedule", 1, 0, 'C'},
                                 {"req-updates", 1, 0, 'K'}, {0, 0, 0, 0}};
  int c;
  while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
    switch (c) {
      case 's': G.size_gb = atof(optarg); break;
      case 'h': G.hot_gb = atof(optarg); break;
      case 'f': G.hot_frac = atof(optarg); break;
      case 't': G.threads = atoi(optarg); break;
      case 'd': G.duration = atof(optarg); break;
      case 'S': G.shift_s = atof(optarg); break;
      case 'r': G.seed = strtoull(optarg, NULL, 0); break;
      case 'F': G.start_file = optarg; break;
      case 'D': G.start_delay = atof(optarg); break;
      case 'C': sched = optarg; break;
      case 'K': req_updates = atoi(optarg); break;
      default: fprintf(stderr, "bad option\n"); return 2;
    }
  }
  if (G.threads < 1 || G.size_gb <= 0 || G.hot_gb <= 0 || G.hot_gb > G.size_gb) {
    fprintf(stderr, "invalid --threads/--size-gb/--hot-gb\n");
    return 2;
  }

  if (sched) {
    if (parse_schedule(sched) != 0 || req_updates < 1) {
      fprintf(stderr, "invalid --schedule (DUR:RATE[s],...) or --req-updates\n");
      return 2;
    }
    G.duration = SEG[nseg - 1].t0 + SEG[nseg - 1].dur;
    lam_scale = 1e6 / (double)req_updates / (double)G.threads;
    nsec = (int)ceil(G.duration) + 2;
  }

  size_t bytes = ((size_t)(G.size_gb * 1073741824.0) + 4095) & ~(size_t)4095;
  nelem = bytes / sizeof(uint64_t);
  hot_elems = ((size_t)(G.hot_gb * 1073741824.0) / sizeof(uint64_t)) & ~(size_t)511;
  if (hot_elems < 512) hot_elems = 512;

  table = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (table == MAP_FAILED) {
    perror("mmap");
    return 1;
  }
  madvise(table, bytes, MADV_NOHUGEPAGE);
  counters = aligned_alloc(64, sizeof(counter_t) * (size_t)G.threads);
  memset(counters, 0, sizeof(counter_t) * (size_t)G.threads);

  pthread_t* th = malloc(sizeof(pthread_t) * (size_t)G.threads);
  for (int i = 0; i < G.threads; i++) pthread_create(&th[i], NULL, init_worker, (void*)(intptr_t)i);
  for (int i = 0; i < G.threads; i++) pthread_join(th[i], NULL);

  printf("READY pid=%d pages=%zu\n", (int)getpid(), bytes / 4096);
  fflush(stdout);

  if (G.start_file) {
    struct stat st;
    while (stat(G.start_file, &st) != 0) usleep(100000);
  }
  if (G.start_delay > 0) usleep((useconds_t)(G.start_delay * 1e6));

  if (sched) {
    hist = malloc(sizeof(uint32_t*) * (size_t)G.threads);
    sops = malloc(sizeof(uint64_t*) * (size_t)G.threads);
    for (int i = 0; i < G.threads; i++) {
      hist[i] = calloc((size_t)nsec * NB, sizeof(uint32_t));
      sops[i] = calloc((size_t)nsec, sizeof(uint64_t));
    }
  }
  t_start = now_s();
  for (int i = 0; i < G.threads; i++)
    pthread_create(&th[i], NULL, sched ? server_worker : worker, (void*)(intptr_t)i);

  uint64_t prev = 0;
  double next = 1.0;
  while (now_s() - t_start < G.duration) {
    double t = now_s() - t_start;
    if (t >= next) {
      uint64_t cur = total_ops();
      size_t hs = G.shift_s > 0 ? hot_start((uint64_t)(t / G.shift_s)) : hot_start(0);
      if (sched) {
        int g = 0;
        while (g < nseg - 1 && t >= SEG[g].t0 + SEG[g].dur) g++;
        hs = hot_start(SEG[g].hot);
      }
      printf("{\"t\":%.1f,\"updates_per_s\":%.0f,\"hot_page\":%zu}\n", t, (double)(cur - prev),
             hs / 512);
      fflush(stdout);
      prev = cur;
      next += 1.0;
    }
    usleep(20000);
  }
  for (int i = 0; i < G.threads; i++) pthread_join(th[i], NULL);

  double elapsed = now_s() - t_start;
  uint64_t ops = total_ops();
  printf("{\"type\":\"summary\",\"elapsed_s\":%.2f,\"updates\":%llu,\"updates_per_s\":%.0f}\n",
         elapsed, (unsigned long long)ops, (double)ops / elapsed);
  if (sched) server_report();
  return 0;
}
