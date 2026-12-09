// memtest: MemTest: 4.0+1.0, a multi-threaded RAM stability tester for Linux. Kernels in kernels.c.
// Default (classic) mode: thread count and memory sizing as 32-bit worker processes would need.
// --linux: same tests and order; one thread per CPU, all free memory, locked, 2 MB pages.
// usage: memtest <config.cfg> [--linux] [--cycles N] [--threads N] [--mem MB]
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "kernels.h"

enum { F_NONE, F_SIMPLE, F_REFRESH, F_MIRROR, F_MIRROR128, F_BLOCKMOVE };
typedef struct { int32_t enable, block; int func; mt_test t; } test_cfg;
static const char *fn_name[] = { "", "SimpleTest", "RefreshStable", "MirrorMove", "MirrorMove128", "BlockMove" };

static struct {
    char name[128];
    int32_t cores, tests, time, cycles, channels, interleave, width, opblock, window, gran, reserved, capable, debug;
    uint8_t seq[32];
    int nseq;
    test_cfg test[16];
    mt_global g;
} C;

// ---------------------------------------------------------------- config
typedef struct { const char *key; int32_t *v; int32_t def, min, max; } num_key;

// "0x..", "..h" or hex letters = hex, else decimal. Out of range = default.
static void set_num(const num_key *k, const char *v)
{
    while (*v == ' ') v++;
    int hex = v[0] == '0' && v[1] == 'x';
    for (const char *s = v; !hex && *s && (isxdigit((unsigned char)*s) || *s == '.' || *s == 'h' || *s == 'H'); s++)
        hex = !isdigit((unsigned char)*s) && *s != '.';
    long long n = hex ? (long long)(int32_t)strtoul(v, NULL, 16) : strtoll(v, NULL, 10);
    if (n < k->min || n > k->max) {
        fprintf(stderr, "config: %s=%s out of range [%d, %d], using default %d\n", k->key, v, k->min, k->max, k->def);
        n = k->def;
    }
    *k->v = (int32_t)n;
}

static void parse_seq(const char *s)   // up to 32 numbers, any separator, stored as bytes
{
    C.nseq = 0;
    while (*s && C.nseq < 32) {
        if (!isdigit((unsigned char)*s)) { s++; continue; }
        C.seq[C.nseq++] = (uint8_t)strtoul(s, (char **)&s, 10);
    }
}

static void load_cfg(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); exit(2); }
    const num_key mk[] = {
        { "Cores", &C.cores, 0, 0, 256 }, { "Tests", &C.tests, 6, 2, 16 },
        { "Time (%)", &C.time, 100, 0, 10000 }, { "Cycles", &C.cycles, 3, 0, 250 },
        { "Channels", &C.channels, 2, 1, 3 }, { "Interleave Type", &C.interleave, 1, 0, 1 },
        { "Single DIMM width, bits", &C.width, 64, 64, 64 }, { "Operation Block, byts", &C.opblock, 64, 64, 64 },
        { "Testing Window Size (Mb)", &C.window, 1024, 512, 1536 },
        { "Lock Memory Granularity (Mb)", &C.gran, 16, 1, 512 },
        { "Reserved Memory for Windows (Mb)", &C.reserved, 128, 0, 1024 },
        { "Capable", &C.capable, 1, INT_MIN, INT_MAX }, { "Debug Level", &C.debug, 1, 0, 7 },
    };
    for (size_t i = 0; i < sizeof mk / sizeof *mk; i++) *mk[i].v = mk[i].def;
    for (int t = 0; t < 16; t++) C.test[t] = (test_cfg){ 1, 16, F_NONE, { 0, 0, 0, 0, 100 } };
    parse_seq("6,12,14,2,15,10,5,1,4,3,0,13,9,7,8,1,11");   // default sequence

    char line[512], sec[64] = "";
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '[') { sscanf(line, "[%63[^]]", sec); continue; }
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        const char *k = line, *v = eq + 1;
        int ti;
        if (!strcmp(sec, "Main Section") || !strcmp(sec, "Global Memory Setup")) {
            if (!strcmp(k, "Config Name")) snprintf(C.name, sizeof C.name, "%s", v);
            else if (!strcmp(k, "Test Sequence")) parse_seq(v);
            else for (size_t i = 0; i < sizeof mk / sizeof *mk; i++) if (!strcmp(k, mk[i].key)) set_num(&mk[i], v);
        } else if (sscanf(sec, "Test%d", &ti) == 1 && ti >= 0 && ti < 16) {
            test_cfg *t = &C.test[ti];
            const num_key tk[] = {
                { "Enable", &t->enable, 1, 0, 1 }, { "Time (%)", (int32_t *)&t->t.time_pct, 100, 0, 255 },
                { "Pattern Mode", (int32_t *)&t->t.mode, 0, INT_MIN, INT_MAX },
                { "Pattern Param0", (int32_t *)&t->t.p0, 0, INT_MIN, INT_MAX },
                { "Pattern Param1", (int32_t *)&t->t.p1, 0, INT_MIN, INT_MAX },
                { "Parameter", (int32_t *)&t->t.parameter, 0, INT_MIN, INT_MAX },
                { "Test Block Size (Mb)", &t->block, 16, INT_MIN, INT_MAX },
            };
            if (!strcmp(k, "Function")) {
                for (int i = 1; i < 6; i++) if (!strcasecmp(v, fn_name[i])) t->func = i;
                if (t->func == F_NONE) { fprintf(stderr, "config: [Test%d] unknown Function=%s\n", ti, v); exit(2); }
            } else for (size_t i = 0; i < sizeof tk / sizeof *tk; i++) if (!strcmp(k, tk[i].key)) set_num(&tk[i], v);
        }
    }
    fclose(f);
    for (int i = 0; i < C.nseq; i++) if (C.seq[i] >= 16) { C.nseq = i; break; }   // entry >= 16 ends it
    for (int t = 0; t < C.tests; t++)
        if (C.test[t].enable && C.test[t].func == F_NONE) { fprintf(stderr, "config: [Test%d] has no Function\n", t); exit(2); }
    if (C.test[0].enable && C.test[0].func != F_REFRESH) {
        fprintf(stderr, "config: Test0 must be RefreshStable (test 0 is the background pattern)\n");
        exit(2);
    }
    for (int t = 1; t < C.tests; t++)
        if (C.test[t].enable && C.test[t].func == F_BLOCKMOVE) {
            fprintf(stderr, "warning: [Test%d] BlockMove is not implemented, skipped\n", t);
            C.test[t].enable = 0;
        }
    C.g = (mt_global){ (uint32_t)C.time, (uint32_t)C.channels, (uint32_t)C.interleave, (uint32_t)C.width, (uint32_t)C.opblock, 0 };
}

// ---------------------------------------------------------------- memory sizing
static long meminfo_kb(const char *key)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char l[128];
    long v = 0;
    size_t k = strlen(key);
    while (f && fgets(l, sizeof l, f))
        if (!strncmp(l, key, k) && l[k] == ':') { v = atol(l + k + 1); break; }
    if (f) fclose(f);
    return v;
}

// wait until available memory is stable for 10 reads, 20 ms apart.
static int32_t stable_avail_mb(void)
{
    usleep(100000);
    int32_t a = (int32_t)(meminfo_kb("MemAvailable") >> 10);
    // shortcut: no hard limit is needed in principle; Linux MemAvailable jitters by a few MB, so give up after ~2 s
    for (int left = 10, tries = 0; left > 0 && tries < 100; tries++) {
        usleep(20000);
        int32_t b = (int32_t)(meminfo_kb("MemAvailable") >> 10);
        if (b != a) { a = b; left = 10; } else left--;
    }
    return a;
}

// Classic mode thread count: each 32-bit-sized worker holds at most 7/8 of a window, so
// big-memory machines get more workers than CPUs.
static int mt_threads(long ncpu, int32_t avail)
{
    int32_t n = C.cores;
    if (n == 0) {
        n = avail / (C.window - C.window / 8);
        if (n <= ncpu) n = (int32_t)ncpu;
        if (n >= 256) n = 256;
    }
    if (n <= 0) n = 1;
    int32_t lim = (avail - avail / 8) / (2 * C.gran);
    if (n > lim) n = lim;
    return n > 0 ? n : 1;
}

// MB per worker for this cycle.
static int32_t mt_mb_per_thread(int n, int32_t avail, long total_kb, long swap_kb)
{
    int32_t total = (int32_t)(((total_kb >> 6) + 15) >> 4);
    if ((total & 0xff) == 0xff) total++;
    int32_t r = C.reserved;
    if (swap_kb <= 0) {                        // no swap -> keep more back
        int32_t x = total / 16 + 256;
        if (x >= total / 2) x = total / 2;
        if (x >= 1024) x = 1024;
        if (x > r) r = x;
    }
    int32_t mb = avail - r;
    if (mb <= total / 8) { mb = total / 8; if (mb <= 16) mb = 16; }
    mb /= n;
    if (mb >= C.window) mb = C.window;         // one window per worker
    mb /= C.gran;
    return (mb ? mb : 1) * C.gran;
}

// Test Block Size: 0..3 = window/(n+1), otherwise MB, capped at the window.
static size_t block_bytes(const test_cfg *T, size_t wsz)
{
    uint32_t b = (uint32_t)T->block;
    if (b > 3) { b <<= 20; if (!b) b = 1 << 20; }
    if ((int32_t)b > (int32_t)((uint32_t)C.window << 20)) b = (uint32_t)C.window << 20;
    size_t s = b;
    if (b <= 15) {
        size_t g = (size_t)C.gran << 20;
        s = wsz / (b + 1) / g;
        s = (s ? s : 1) * g;
    }
    if (s > wsz) s = wsz;
    s &= ~(size_t)4095;
    return s ? s : 4096;
}

// ---------------------------------------------------------------- status and errors
// Plain mode prints lines; the terminal view (tui) keeps them for the screen instead.
static atomic_int stop;                              // set by SIGINT and read by every thread (lock-free: signal-safe)
static atomic_long errs[16], printed;
static int tui, linux_mode;
static atomic_int alloc_failed;                      // errno of a failed test-memory mmap, 0 = none
static atomic_int cur_cycle;                         // shared with the UI thread (draw, report)
static _Atomic double t_start, t_cycle, prev_cycle;
static char mem_line[200], page_line[160], note[320], err_ring[8][224];
static pthread_mutex_t ui_lock = PTHREAD_MUTEX_INITIALIZER;

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static char *hms(char *b, double s)
{
    int t = (int)s;
    sprintf(b, "%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
    return b;
}

#define INFO(line, ...) info(line, sizeof line, __VA_ARGS__)
static void info(char *line, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&ui_lock);
    vsnprintf(line, n, fmt, ap);
    pthread_mutex_unlock(&ui_lock);
    va_end(ap);
    if (!tui) { printf("%s\n", line); fflush(stdout); }
}

static void report(int t, int th, size_t off, __m128i e, const mt_loc *l)
{
    uint32_t m[4];
    char tb[16], at[64] = "";
    _mm_storeu_si128((__m128i *)m, e);
    if (l && l->scanned && l->nbad)
        snprintf(at, sizeof at, ", first at +0x%zx, %zu bad lane(s)", off + l->first, l->nbad);
    else if (l && l->scanned) snprintf(at, sizeof at, ", not repeatable");   // correct on a re-read: the read went wrong
    atomic_fetch_add(&errs[t], 1);
    long k = atomic_fetch_add(&printed, 1);
    pthread_mutex_lock(&ui_lock);
    snprintf(err_ring[k % 8], sizeof err_ring[0], "%s  test %d, cycle %d, thread %d, +%zu MB, xor mask %08x%08x%08x%08x%s",
             hms(tb, now() - t_start), t, cur_cycle, th, off >> 20, m[3], m[2], m[1], m[0], at);
    if (!tui && k < 100) { printf("*** ERROR %s\n", err_ring[k % 8]); fflush(stdout); }
    pthread_mutex_unlock(&ui_lock);
}

// ---------------------------------------------------------------- one test step on one window
static int refresh_on(void) { return C.test[0].enable != 0; }

static int kernel(const test_cfg *T, uint8_t *a, size_t n, __m128i *e, mt_loc *l)
{
    *e = _mm_setzero_si128();
    switch (T->func) {
    case F_SIMPLE: return mt_simple(a, n, &T->t, &C.g, e, l);
    case F_REFRESH: return mt_refresh_verify(a, n, &C.g, e, l);
    case F_MIRROR: return mt_mirror(a, n, &T->t, &C.g);
    case F_MIRROR128: return mt_mirror128(a, n, &T->t, &C.g);
    default: return 0;                         // BlockMove: not implemented, load_cfg disables it
    }
}

// Every block: check the RefreshStable pattern left by the previous step, run the test, refill.
// Data-preserving tests (MirrorMove*) run first and are verified after.
static void run_step(int t, uint8_t *w, size_t wsz, int th, uint8_t *base)
{
    const test_cfg *T = &C.test[t];
    if (t >= C.tests || !T->enable) return;
    int keep = T->func == F_MIRROR || T->func == F_MIRROR128;
    if (keep && !refresh_on()) return;
    size_t blk = block_bytes(T, wsz), rem = wsz;
    uint8_t *a = w;
    __m128i e;
    mt_loc l = { 0 };
    do {
        // Linux mode: the last block takes the remainder, so no part of the window skips the test (classic: as TM5)
        if (linux_mode && rem < 2 * blk) blk = rem;
        size_t off = (size_t)(a - base);
        if (keep) {
            l.scanned = 0;
            if (!kernel(T, a, blk, &e, &l)) report(t, th, off, e, &l);
            if (!mt_refresh_verify(a, blk, &C.g, &e, &l)) { report(t, th, off, e, &l); mt_refresh_fill(a, blk, &C.g); }
        } else {
            if (refresh_on() && !mt_refresh_verify(a, blk, &C.g, &e, &l)) { report(0, th, off, e, &l); mt_refresh_fill(a, blk, &C.g); }
            if (t) {
                l.scanned = 0;
                if (!kernel(T, a, blk, &e, &l)) report(t, th, off, e, &l);
                if (refresh_on()) mt_refresh_fill(a, blk, &C.g);
            }
        }
        a += blk;
        rem -= blk;
    } while (rem >= blk && !stop);
}

// Step -1 = initial fill, step nseq = final verify, else Test Sequence entry.
static void run_item(int step, uint8_t *w, size_t wsz, int th, uint8_t *base)
{
    __m128i e;
    mt_loc l = { 0 };
    if (step < 0) { if (refresh_on()) mt_refresh_fill(w, wsz, &C.g); }
    else if (step == C.nseq) { if (refresh_on() && !mt_refresh_verify(w, wsz, &C.g, &e, &l)) report(0, th, (size_t)(w - base), e, &l); }
    else run_step(C.seq[step], w, wsz, th, base);
}

// Progress model: the bytes one thread sweeps in a step (every write pass, verify round and mirror round over a
// block; the kernels count the same sweeps into mt_swept). Mirrors run_step / run_item block by block.
static double block_sweeps(int t)
{
    if (t < 0 || t >= C.tests || !C.test[t].enable) return 0;
    const test_cfg *T = &C.test[t];
    const double r = refresh_on(), n = mt_repeats(&T->t, &C.g);
    if (T->func == F_MIRROR || T->func == F_MIRROR128) return r ? n + 1 : 0;   // the mirror, then the refresh check
    const double k = T->func == F_SIMPLE ? 4 * (1 + n) : T->func == F_REFRESH ? 1 : 0;
    return r + (t ? k + r : 0);   // refresh check, the test, refill
}

static double step_cost(int step, size_t wsz)
{
    if (step < 0 || step == C.nseq) return refresh_on() ? (double)wsz : 0;   // fill / final verify
    const int t = C.seq[step];
    const double per = block_sweeps(t);
    if (!per) return 0;
    size_t blk = block_bytes(&C.test[t], wsz), rem = wsz;
    double cost = 0;
    if (!blk) return 0;
    do {
        if (linux_mode && rem < 2 * blk) blk = rem;
        cost += per * (double)blk;
        rem -= blk;
    } while (rem >= blk);
    return cost;
}

// ---------------------------------------------------------------- shared runner state
static int nthreads;
static size_t mem_override_mb;
static pthread_barrier_t bar;
static int cont = 1;
static atomic_int last_done = -2, *thr_step;   // last step all threads finished; step each thread is on
static atomic_ulong *thr_swept;                 // bytes swept by each thread in its current step (kernels count them)
static _Atomic double step_total[34];          // bytes one thread sweeps per step, index step + 1
static atomic_long step_us[34];                 // thread-microseconds spent per step this cycle
static int progress_lines;
static void print_weights(const char *kind, int measured)
{
    char b[1024];
    int n = snprintf(b, sizeof b, "weights %s", kind);
    for (int s = 0; s <= C.nseq + 1 && n < (int)sizeof b - 16; s++)
        n += snprintf(b + n, sizeof b - n, " %.3f", measured ? step_us[s] / 1e6 : step_total[s] / 1048576);
    puts(b);
    fflush(stdout);
}

static void progress(int s)
{
    last_done = s;
    if (tui) return;
    char b[16] = "fill";
    if (s == C.nseq) strcpy(b, "verify");
    else if (s >= 0) sprintf(b, "test %2d", C.seq[s]);
    long e = 0;
    for (int t = 0; t < 16; t++) e += errs[t];
    printf("cycle %d  step %2d/%d  %-8s  %7.1f s   total %.1f min   errors %ld\n", cur_cycle, s + 2, C.nseq + 2, b,
           now() - t_cycle, (now() - t_start) / 60, e);
    fflush(stdout);
}

// Barrier where one thread decides whether to run another cycle; all threads see the same answer.
static int next_cycle(int cycle)
{
    if (pthread_barrier_wait(&bar) == PTHREAD_BARRIER_SERIAL_THREAD) {
        cont = !stop && !(C.cycles && cycle >= C.cycles);
        if (cont) {   // before the next "cycle" line, so no stale step of this cycle is reported after it
            if (progress_lines && !tui) print_weights("measured", 1);   // a whole cycle ran: real step durations
            for (int i = 0; i < nthreads; i++) { thr_step[i] = -2; thr_swept[i] = 0; }
        }
    }
    pthread_barrier_wait(&bar);
    return cont;
}

static void populate(uint8_t *p, size_t n, int warn)
{
    if (mlock(p, n)) {
        if (warn) INFO(note, "warning: mlock failed (%s): memory can be swapped out; run as root", strerror(errno));
        memset(p, 0, n);
    }
}

// ---------------------------------------------------------------- runner
// Each thread is one worker: own memory, whole sequence on its own, threads meet only
// at cycle boundaries; memory is freed and resized every cycle.
// Classic mode: worker count and sizing from mt_threads/mt_mb_per_thread, one window per thread.
// --linux: one thread per CPU (64-bit needs no oversubscription), all free memory, split per thread
// into equal windows of at most Testing Window Size, so block sizes behave as in classic mode; locked, 2 MB pages.

// ---------------------------------------------------------------- page sizes
// Each cycle tests one page size, rotating through page_kb[]. 4 KB: MADV_NOHUGEPAGE. Larger sizes:
// MADV_HUGEPAGE, and the kernel picks the largest size enabled in sysfs. A program can't choose an
// mTHP size (16 KB..1 MB) itself, so as root memtest enables only the cycle's size (as "madvise")
// and puts the original settings back during 4 KB cycles and on exit (not after SIGKILL).
#define THP "/sys/kernel/mm/transparent_hugepage"
static int page_kb[16], npage, cur_kb = 4, thp_root, page_usable;   // usable: the size MADV_HUGEPAGE gets now (0: none)
static int thp_kb[16], nthp;               // sizes with a per-size control
static int pmd_kb = 2048;                  // PMD-mapped THP size (hpage_pmd_size)
static char thp_path[16][80], thp_saved[16][16];
static volatile sig_atomic_t thp_changed;
static long nr_base;                       // nr_anon of this cycle's size before allocating

static int bracketed(const char *path, char *out, size_t n)   // the [selected] word of a sysfs choice
{
    char b[128] = "";
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char *ok = fgets(b, sizeof b, f);
    fclose(f);
    char *a = ok ? strchr(b, '[') : NULL, *z = a ? strchr(a, ']') : NULL;
    if (!z) return 0;
    snprintf(out, n, "%.*s", (int)(z - a - 1), a + 1);
    return 1;
}

static void thp_set(int i, const char *v)   // async-signal-safe: also used from signal handlers
{
    int fd = open(thp_path[i], O_WRONLY);
    if (fd < 0) return;
    if (write(fd, v, strlen(v)) < 0) {}
    close(fd);
}

static void thp_restore(void)
{
    if (!thp_changed) return;
    for (int i = 0; i < nthp; i++) thp_set(i, thp_saved[i]);
    thp_changed = 0;
}

static long thp_nr_anon(int kb)   // system-wide count of anonymous folios of this size (-1: unknown)
{
    char path[96];
    long n = -1;
    snprintf(path, sizeof path, THP "/hugepages-%dkB/stats/nr_anon", kb);
    FILE *f = fopen(path, "r");
    if (f && fscanf(f, "%ld", &n) != 1) n = -1;
    if (f) fclose(f);
    return n;
}

static int kb_desc(const void *a, const void *b) { return *(const int *)b - *(const int *)a; }

static void pages_init(void)
{
    char top[16] = "never", v[16];
    // One THP switcher at a time, locked before the settings are read: a second one would save the first
    // one's switched values as the originals and put those back at exit. The lock lives until exit.
    int lock = -1;
    if (geteuid() == 0) {
        lock = open("/run/memtest-thp.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (lock >= 0 && flock(lock, LOCK_EX | LOCK_NB)) {
            close(lock);
            lock = -1;
            INFO(note, "warning: another memtest is switching THP sizes: this run only uses the sizes it gets without switching");
        }
    }
    bracketed(THP "/enabled", top, sizeof top);
    // The sizes this kernel offers: every hugepages-<N>kB folder, largest first. Only those with an
    // `enabled` switch can back this process's memory (e.g. 8 kB may exist for shmem only).
    int sizes[15], n = 0;   // 15: page_kb[] also holds 4 KB
    DIR *d = opendir(THP);
    for (struct dirent *e; d && n < 15 && (e = readdir(d));) {
        int kb, end = 0;
        if (sscanf(e->d_name, "hugepages-%dkB%n", &kb, &end) == 1 && end && !e->d_name[end] && kb > 4) sizes[n++] = kb;
    }
    if (d) closedir(d);
    qsort(sizes, n, sizeof *sizes, kb_desc);
    FILE *f = fopen(THP "/hpage_pmd_size", "r");   // bytes; the size the top switch and AnonHugePages refer to
    long pmd = 0;
    if (f && fscanf(f, "%ld", &pmd) != 1) pmd = 0;
    if (f) fclose(f);
    if (pmd >= 8192) pmd_kb = (int)(pmd >> 10);
    int usable = 0;   // largest size this process can get without changing anything
    for (int i = 0; i < n; i++) {
        snprintf(thp_path[nthp], sizeof thp_path[0], THP "/hugepages-%dkB/enabled", sizes[i]);
        if (!bracketed(thp_path[nthp], v, sizeof v)) continue;
        if (!usable && (!strcmp(v, "always") || !strcmp(v, "madvise") || (!strcmp(v, "inherit") && strcmp(top, "never"))))
            usable = sizes[i];
        strcpy(thp_saved[nthp], v);
        thp_kb[nthp++] = sizes[i];
    }
    if (!nthp && pmd >= 8192 && bracketed(THP "/enabled", v, sizeof v)) {   // kernel < 6.8: no per-size switches, the top one drives the PMD size
        snprintf(thp_path[0], sizeof thp_path[0], THP "/enabled");
        strcpy(thp_saved[0], v);
        thp_kb[nthp++] = pmd_kb;
        if (strcmp(v, "never")) usable = pmd_kb;
    }
    page_usable = usable;
    thp_root = nthp && lock >= 0 && access(thp_path[0], W_OK) == 0;
    if (!linux_mode) { page_kb[npage++] = 4; return; }   // classic: plain 4 KB pages
    if (thp_root) {   // the largest (2 MB on x86), 4 KB, then every other size from the largest
        for (int i = 0; i < nthp; i++) {
            page_kb[npage++] = thp_kb[i];
            if (i == 0) page_kb[npage++] = 4;
        }
    } else {
        if (usable) page_kb[npage++] = usable;
        page_kb[npage++] = 4;
    }
}

static char *kb_str(char *b, int kb)
{
    if (kb >= 1024) sprintf(b, "%d MB", kb >> 10); else sprintf(b, "%d KB", kb);
    return b;
}

static int page_rootless(int kb) { return kb == 4 || kb == page_usable; }

// --pages 2m,64k,4k (or KB numbers): use these sizes, one per cycle. 0 = ok, else prints why not.
static int pages_parse(const char *arg)
{
    char buf[256], kb[16];
    snprintf(buf, sizeof buf, "%s", arg);
    npage = 0;
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
        char *e;
        long v = strtol(t, &e, 10);
        if (*e == 'm' || *e == 'M') v *= 1024, e++;
        else if (*e == 'k' || *e == 'K') e++;
        int ok = !*e && e != t && v == 4;
        for (int i = 0; i < nthp && !ok && !*e && e != t; i++) ok = thp_kb[i] == v;
        if (!ok) return fprintf(stderr, "--pages: %s is not a page size this kernel offers\n", t), 1;
        if (!page_rootless((int)v) && !thp_root)
            return fprintf(stderr, geteuid() ? "--pages: %s pages need root (THP sizes are switched system-wide)\n"
                                             : "--pages: %s pages can't be switched now (another memtest is switching THP sizes)\n",
                           kb_str(kb, (int)v)), 1;
        if (npage == 16) return fprintf(stderr, "--pages: at most 16 entries\n"), 1;
        page_kb[npage++] = (int)v;
    }
    return npage ? 0 : (fprintf(stderr, "--pages: no sizes given\n"), 1);
}

static long pages_cycle(int cycle)   // pick and enable this cycle's page size; returns the nr_anon baseline
{
    cur_kb = page_kb[(cycle - 1) % npage];
    if (thp_root) {
        if (cur_kb == 4) thp_restore();
        else {
            thp_changed = 1;
            for (int i = 0; i < nthp; i++) thp_set(i, thp_kb[i] == cur_kb ? "madvise" : "never");
        }
    }
    return cur_kb > 4 && cur_kb != pmd_kb ? thp_nr_anon(cur_kb) : -1;
}
static size_t thr_bytes, win_bytes;
static int alt_polarity;   // --alt-polarity
static atomic_int step_done[34];   // threads finished per step; the last one prints progress

// SimpleTest writes a block and reads it back right away, many times. When the blocks of all threads sharing the
// L3 fit in it, most of those reads are cache hits, not DRAM reads: say so (the kernels stay as in TM5).
static void warn_cache_resident(void)
{
    char path[96], v[256] = "";
    long l3_kb = 0;
    int sharers = 0;
    for (int i = 0; i < 10 && !l3_kb; i++) {
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu0/cache/index%d/level", i);
        FILE *f = fopen(path, "r");
        int level = 0;
        if (!f) break;
        if (fscanf(f, "%d", &level) != 1) level = 0;
        fclose(f);
        if (level != 3) continue;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu0/cache/index%d/size", i);   // "36864K"
        if ((f = fopen(path, "r"))) { if (fscanf(f, "%ld", &l3_kb) != 1) l3_kb = 0; fclose(f); }
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu0/cache/index%d/shared_cpu_list", i);   // "0-15,32-47"
        if ((f = fopen(path, "r"))) { if (!fgets(v, sizeof v, f)) v[0] = 0; fclose(f); }
    }
    for (char *p = v; *p;) {   // count the CPUs in the list
        long a = strtol(p, &p, 10), b = a;
        if (*p == '-') b = strtol(p + 1, &p, 10);
        sharers += (int)(b - a + 1);
        while (*p && !isdigit((unsigned char)*p)) p++;
    }
    if (!l3_kb || !sharers) return;
    int k = nthreads < sharers ? nthreads : sharers;   // threads on one L3 at a time
    char list[96] = "";
    size_t n = 0, max_blk = 0;
    for (int t = 1; t < C.tests; t++) {
        if (!C.test[t].enable || C.test[t].func != F_SIMPLE) continue;
        size_t blk = block_bytes(&C.test[t], win_bytes);
        if ((blk >> 10) * (size_t)k > (size_t)l3_kb || n >= sizeof list - 8) continue;
        n += (size_t)snprintf(list + n, sizeof list - n, "%s%d", n ? ", " : "", t);
        if (blk > max_blk) max_blk = blk;
    }
    if (n)
        INFO(note, "warning: SimpleTest blocks of test(s) %s (up to %zu MB) x %d threads fit in the %ld MB L3: "
                   "their read rounds mostly hit the cache, not DRAM (more threads or bigger blocks avoid it)",
             list, max_blk >> 20, k, l3_kb >> 10);
}

static void size_cycle(int cycle)
{
    int32_t mb, gran = C.gran;
    if (linux_mode) {
        int32_t avail = mem_override_mb ? (int32_t)mem_override_mb : stable_avail_mb() - 1024;   // keep 1 GB for Linux
        mb = avail / nthreads / gran * gran;
    } else
        mb = mem_override_mb ? (int32_t)(mem_override_mb / nthreads / gran * gran)
                             : mt_mb_per_thread(nthreads, stable_avail_mb(), meminfo_kb("MemTotal"), meminfo_kb("SwapTotal"));
    if (mb < gran) mb = gran;
    if (!linux_mode && mb > C.window) mb = C.window;
    int nw = (mb + C.window - 1) / C.window;
    int32_t wmb = mb / nw / gran * gran;
    win_bytes = (size_t)wmb << 20;
    thr_bytes = win_bytes * nw;
    long tot = (long)wmb * nw * nthreads;
    INFO(mem_line, "cycle %d: %d threads x %d window(s) x %d MB = %ld MB (%.0f%% of RAM)", cycle, nthreads, nw, wmb, tot,
         100.0 * tot / (meminfo_kb("MemTotal") >> 10));
    if (cycle == 1) warn_cache_resident();
}

static void *worker(void *arg)
{
    int th = (int)(intptr_t)arg;
    mt_swept = &thr_swept[th];
    for (int cycle = 1;; cycle++) {
        if (th == 0) {
            if (cycle > 1) prev_cycle = now() - t_cycle;
            cur_cycle = cycle;
            C.g.invert = alt_polarity && cycle % 2 == 0;
            last_done = -2;
            size_cycle(cycle);
            nr_base = pages_cycle(cycle);
            for (int i = 0; i < 34; i++) step_done[i] = step_us[i] = 0;
            size_t nwin = (thr_bytes + win_bytes - 1) / win_bytes;
            for (int s = -1; s <= C.nseq; s++) step_total[s + 1] = (double)nwin * step_cost(s, win_bytes);
            if (cycle == 1 && progress_lines && !tui) print_weights("model", 0);
        }
        thr_step[th] = -2;
        pthread_barrier_wait(&bar);
        uint8_t *m = mmap(NULL, thr_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) {   // end the run cleanly: the summary keeps the errors of earlier cycles
            alloc_failed = errno ? errno : ENOMEM;
            INFO(note, "error: could not allocate %zu MB of test memory (%s)", thr_bytes >> 20, strerror(alloc_failed));
            stop = 1;
            m = NULL;
        } else {
            madvise(m, thr_bytes, cur_kb == 4 ? MADV_NOHUGEPAGE : MADV_HUGEPAGE);
            populate(m, thr_bytes, th == 0 && cycle == 1);
        }
        if (pthread_barrier_wait(&bar) == PTHREAD_BARRIER_SERIAL_THREAD) {
            char kb[16];
            double total = (double)thr_bytes * nthreads, got = -1;   // bytes on the requested size, -1: unknown
            if (cur_kb == pmd_kb) {   // AnonHugePages counts PMD-mapped THP only
                FILE *f = fopen("/proc/self/smaps_rollup", "r");
                char l[128];
                long huge = 0;
                while (f && fgets(l, sizeof l, f)) sscanf(l, "AnonHugePages: %ld", &huge);
                if (f) fclose(f);
                got = (double)(huge << 10);
            } else if (cur_kb > 4) {
                long n = thp_nr_anon(cur_kb);
                if (n >= 0 && nr_base >= 0) got = (double)(n - nr_base) * cur_kb * 1024;
            }
            if (cur_kb == 4) INFO(page_line, "pages: 4 KB");
            else if (got < 0) INFO(page_line, "pages: %s", kb_str(kb, cur_kb));
            else INFO(page_line, "pages: %s (%.0f%% of memory)%s", kb_str(kb, cur_kb), got > total ? 100.0 : 100 * got / total,
                      got > 0 || thp_root ? "" : " (enable THP: echo madvise > " THP "/enabled)");
            t_cycle = now();
        }
        pthread_barrier_wait(&bar);
        for (int s = -1; m && s <= C.nseq && !stop; s++) {
            thr_swept[th] = 0;   // before the step number: a reader never pairs the new step with the old count
            thr_step[th] = s;
            double t0 = now();
            for (size_t o = 0; o < thr_bytes && !stop; o += win_bytes) run_item(s, m + o, win_bytes, th, m);
            step_us[s + 1] += (long)((now() - t0) * 1e6);
            if (atomic_fetch_add(&step_done[s + 1], 1) == nthreads - 1) progress(s);
        }
        if (m) munmap(m, thr_bytes);
        if (!next_cycle(cycle)) break;
    }
    return NULL;
}

// ---------------------------------------------------------------- terminal view
static atomic_int ui_quit;
static const char screen_off[] = "\033[?25h\033[?1049l";
static void restore_screen(void) { if (tui) { tui = 0; fputs(screen_off, stdout); fflush(stdout); } }

static void draw(void)
{
    static char b[32768];
    size_t n = 0;
#define P(...) n += (size_t)snprintf(b + n, n < sizeof b ? sizeof b - n : 0, __VA_ARGS__)
    struct winsize ws;
    int rows = !ioctl(1, TIOCGWINSZ, &ws) && ws.ws_row ? ws.ws_row : 40;
    int done = last_done, lo = INT_MAX, hi = -3, steps = C.nseq + 2;
    for (int i = 0; i < nthreads; i++) { int st = thr_step[i]; if (st < lo) lo = st; if (st > hi) hi = st; }
    long etotal = 0, pr = printed;
    for (int t = 0; t < 16; t++) etotal += errs[t];
    char t1[16], t2[16], t3[16];

    pthread_mutex_lock(&ui_lock);
    P("\033[H\033[1;7m MemTest: 4.0+1.0 \033[0m \033[1m%s\033[0m   %s mode\033[K\n",
      C.name, linux_mode ? "optimized" : "classic");
    P(" %s\033[K\n", mem_line);
    if (*page_line) P(" %s\033[K\n", page_line);
    if (*note) P(" \033[33m%s\033[0m\033[K\n", note);
    P("\033[K\n Cycle %d", cur_cycle);
    if (C.cycles) P(" of %d", C.cycles); else P(" (endless)");
    P("   elapsed %s", hms(t1, now() - t_start));
    if (hi < -1) P("   allocating and locking memory...");
    else P("   this cycle %s", hms(t2, now() - t_cycle));
    if (prev_cycle > 0) P("   last cycle %s", hms(t3, prev_cycle));
    P("\033[K\n");
    int d = done + 2, fill = d * 40 / steps;
    P(" [\033[32m%.*s\033[0m%.*s] %d/%d steps", fill, "########################################",
      40 - fill, "........................................", d, steps);
    P("\033[K\n");
    if (hi >= -1 && d < steps) P("   slowest thread on step %d, fastest on step %d\033[K\n", lo + 2, hi + 2);
    P("\033[K\n \033[4m Test  Function        Block        Status              Errors \033[0m\033[K\n");
    for (int t = 0; t < C.tests; t++) {
        const test_cfg *T = &C.test[t];
        char blk[16], st[32];
        const char *col = "";
        uint32_t bs = (uint32_t)T->block;
        if (bs == 0) strcpy(blk, "window");
        else if (bs <= 3) sprintf(blk, "window/%u", bs + 1);
        else sprintf(blk, "%d MB", T->block);
        int occ = 0, k = 0;
        for (int i = 0; i < C.nseq; i++) if (C.seq[i] == t) { occ++; if (i <= done) k++; }
        int running = hi >= 0 && done + 1 >= 0 && done + 1 < C.nseq && C.seq[done + 1] == t;
        if (!T->enable) { strcpy(st, "disabled"); col = "\033[2m"; }
        else if (t == 0) { strcpy(st, "background check"); col = "\033[36m"; }
        else if (!occ) { strcpy(st, "not in sequence"); col = "\033[2m"; }
        else if (running) { sprintf(st, "running  %d/%d", k + 1, occ); col = "\033[1;33m"; }
        else { sprintf(st, "%s %d/%d", k == occ ? "done   " : "pending", k, occ); col = k == occ ? "\033[32m" : ""; }
        long e = errs[t];
        P("  %4d  %-15s %-12s %s%-19s\033[0m %s%6ld\033[0m\033[K\n", t, fn_name[T->func], blk, col, st,
          e ? "\033[1;31m" : "", e);
    }
    P("\033[K\n Sequence: ");
    for (int i = 0; i < C.nseq; i++)
        P(i <= done ? "\033[2m%d\033[0m " : i == done + 1 && hi >= 0 ? "\033[1;7m%d\033[0m " : "%d ", C.seq[i]);
    P("\033[K\n\033[K\n");
    if (!etotal) P(" \033[32mNo errors\033[0m\033[K\n");
    else P(" \033[1;31m%ld error(s)\033[0m, latest:\033[K\n", etotal);
    int used = 0;
    for (size_t i = 0; i < n && i < sizeof b; i++) used += b[i] == '\n';
    long show = pr < 8 ? pr : 8;
    if (show > rows - used - 2) show = rows - used - 2 > 0 ? rows - used - 2 : 0;
    for (long i = pr - show; i < pr; i++) P("   %s\033[K\n", err_ring[i % 8]);
    P("\033[K\n Ctrl+C to stop%s\033[K\033[J", stop ? " (stopping after the current block...)" : "");
    pthread_mutex_unlock(&ui_lock);
    fwrite(b, 1, n < sizeof b ? n : sizeof b, stdout);
    fflush(stdout);
#undef P
}

// --progress (plain mode, for the GUI): every second, the step each thread is on (-2 = allocating), how far
// it is into that step (per mille of the step's bytes swept), and the error count per test.
static void print_threads(void)
{
    char b[4096], d[4096];
    int n = snprintf(b, sizeof b, "threads"), k = snprintf(d, sizeof d, "stepdone");
    for (int i = 0; i < nthreads && n < (int)sizeof b - 8 && k < (int)sizeof d - 8; i++) {
        int s = thr_step[i];
        double sw = (double)thr_swept[i];
        if (thr_step[i] != s) { s = thr_step[i]; sw = 0; }   // moved on meanwhile: the count belongs to the new step
        double tot = s >= -1 ? step_total[s + 1] : 0;
        int pm = s < -1 ? 0 : tot <= 0 ? 1000 : sw >= tot ? 1000 : (int)(sw * 1000 / tot);
        n += snprintf(b + n, sizeof b - n, " %d", s);
        k += snprintf(d + k, sizeof d - k, " %d", pm);
    }
    puts(b);
    puts(d);
    n = snprintf(b, sizeof b, "errors");   // errors so far per test, all cycles (not capped like the ERROR lines)
    for (int t = 0; t < C.tests; t++) n += snprintf(b + n, sizeof b - n, " %ld", (long)errs[t]);
    puts(b);
    fflush(stdout);
}

static void *ui_loop(void *arg)
{
    (void)arg;
    while (!ui_quit) {
        if (tui) draw(); else print_threads();
        usleep(tui ? 500000 : 1000000);
    }
    return NULL;
}

// ---------------------------------------------------------------- main
// First Ctrl+C stops cleanly after the current block; a second one exits at once.
static void on_sigint2(int s)
{
    thp_restore();
    if (tui && write(1, screen_off, sizeof screen_off - 1) < 0) _exit(128 + s);
    long n = 0;
    for (int t = 0; t < 16; t++) n += atomic_load(&errs[t]);   // lock-free: signal-safe
    if (n) {   // a failing run stays a failure for scripts, even when interrupted
        static const char m[] = "\nFAILED (interrupted): errors were found\n";
        if (write(1, m, sizeof m - 1) < 0) {}
        _exit(1);
    }
    _exit(128 + s);
}
static void on_sigint(int s) { (void)s; stop = 1; signal(SIGINT, on_sigint2); }

// ---------------------------------------------------------------- memory pinning
// mlock (keeps the test memory in RAM) needs root, CAP_IPC_LOCK or an unlimited RLIMIT_MEMLOCK.
static int lock_ok(void)
{
    struct rlimit r;
    if (geteuid() == 0 || (!getrlimit(RLIMIT_MEMLOCK, &r) && r.rlim_cur == RLIM_INFINITY)) return 1;
    FILE *f = fopen("/proc/self/status", "r");
    char l[256];
    unsigned long long eff = 0;
    while (f && fgets(l, sizeof l, f) && sscanf(l, "CapEff: %llx", &eff) != 1) {}
    if (f) fclose(f);
    return (eff >> 14) & 1;   // CAP_IPC_LOCK
}

// Interactive runs without pinning: offer `sudo setcap cap_ipc_lock+ep <this binary>`, then restart with it.
static void offer_lock_fix(char **argv)
{
    char self[PATH_MAX], ans[16] = "";
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (lock_ok() || n < 0 || !isatty(0) || !isatty(1)) return;
    self[n] = 0;
    if (getenv("MEMTEST_LOCK_ASKED")) {   // we just applied it and restarted: don't ask in a loop
        fprintf(stderr, "warning: setcap was applied but memory pinning is still off (is %s on a nosuid mount?)\n", self);
        return;
    }
    printf("Memory pinning is off: the kernel may swap parts of the test memory out, and those parts\n"
           "would not be tested. Fix it once (asks for your password):\n  sudo setcap cap_ipc_lock+ep %s\n"
           "Apply it now? [y/N] ", self);
    fflush(stdout);
    if (!fgets(ans, sizeof ans, stdin) || (ans[0] != 'y' && ans[0] != 'Y')) return;
    pid_t p = fork();
    if (p == 0) {
        execlp("sudo", "sudo", "setcap", "cap_ipc_lock+ep", self, (char *)NULL);
        perror("sudo");
        _exit(127);
    }
    int st = 0;
    if (p < 0 || waitpid(p, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st)) {
        fprintf(stderr, "setcap failed: continuing without memory pinning\n");
        return;
    }
    setenv("MEMTEST_LOCK_ASKED", "1", 1);
    execv(self, argv);   // restart: the new capability applies from the next exec
    perror("execv");
}

// --serve: root helper for the GUI, started once through pkexec. Commands on stdin, one per line:
//   run<TAB>arg<TAB>...   start memtest with these arguments (its output goes to our stdout)
//   stop                  Ctrl+C for the running test
// Prints "serve ready" once, and "run exited <code>" when a run ends. When stdin closes (GUI quit or
// crashed) the running test gets SIGTERM, which puts the THP settings back, and the helper exits.
static void serve_cmd(char *cmd, const char *self, pid_t *child)
{
    if (!strcmp(cmd, "stop")) {
        if (*child) kill(*child, SIGINT);
    } else if (!strncmp(cmd, "run\t", 4) && !*child) {
        char *av[64];
        int a = 0;
        av[a++] = (char *)self;
        for (char *t = strtok(cmd + 4, "\t"); t && a < 63; t = strtok(NULL, "\t"))
            if (strcmp(t, "--serve")) av[a++] = t;
        av[a] = NULL;
        fflush(stdout);
        if ((*child = fork()) == 0) {
            int fd = open("/dev/null", O_RDONLY);
            if (fd >= 0) dup2(fd, 0);
            execv(self, av);
            _exit(127);
        }
        if (*child < 0) { printf("run exited 3\n"); fflush(stdout); *child = 0; }
    }
}

static int serve(void)
{
    char self[PATH_MAX], buf[8192];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n < 0) return perror("readlink"), 3;
    self[n] = 0;
    signal(SIGINT, SIG_IGN);
    printf("serve ready\n");
    fflush(stdout);
    pid_t child = 0;
    size_t len = 0;
    for (;;) {
        struct pollfd p = { 0, POLLIN, 0 };
        int r = poll(&p, 1, 200);
        int st;
        if (child && waitpid(child, &st, WNOHANG) == child) {
            printf("run exited %d\n", WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
            fflush(stdout);
            child = 0;
        }
        if (r <= 0) continue;
        ssize_t got = read(0, buf + len, sizeof buf - 1 - len);
        if (got <= 0) break;   // the GUI is gone
        len += (size_t)got;
        buf[len] = 0;
        for (char *nl; (nl = strchr(buf, '\n'));) {
            *nl = 0;
            serve_cmd(buf, self, &child);
            len -= (size_t)(nl + 1 - buf);
            memmove(buf, nl + 1, len + 1);
        }
        if (len == sizeof buf - 1) len = 0;   // overlong line: drop it
    }
    if (child) { kill(child, SIGTERM); waitpid(child, NULL, 0); }
    return 0;
}

// A whole decimal number in [lo, hi], or exit 2: "abc" must not silently become 0 (= endless) or "16G" 16 MB.
static long num_arg(const char *opt, const char *v, long lo, long hi)
{
    char *e;
    errno = 0;
    long n = strtol(v, &e, 10);
    if (errno || e == v || *e || n < lo || n > hi) {
        fprintf(stderr, "%s: expected a number from %ld to %ld, got '%s'\n", opt, lo, hi, v);
        exit(2);
    }
    return n;
}

// EDAC memory-controller totals (all mc*); 0 when no EDAC driver is loaded.
static int edac_counts(long *ce, long *ue)
{
    char path[96];
    int found = 0;
    *ce = *ue = 0;
    for (int i = 0; i < 64; i++) {
        long *dst[2] = { ce, ue };
        const char *name[2] = { "ce_count", "ue_count" };
        for (int k = 0; k < 2; k++) {
            snprintf(path, sizeof path, "/sys/devices/system/edac/mc/mc%d/%s", i, name[k]);
            FILE *f = fopen(path, "r");
            long v = 0;
            if (!f) continue;
            if (fscanf(f, "%ld", &v) == 1) { *dst[k] += v; found = 1; }
            fclose(f);
        }
    }
    return found;
}

#ifndef MEMTEST_NO_MAIN
int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--serve")) return serve();
    if (argc < 2) {
        fprintf(stderr, "usage: %s <config.cfg> [--linux] [--cycles N] [--threads N] [--mem MB] [--pages 2m,4k,...] [--alt-polarity] [--progress] [--list]\n", argv[0]);
        return 2;
    }
    load_cfg(argv[1]);
    int threads = 0, list_only = 0;
    const char *pages_arg = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--linux")) linux_mode = 1;
        else if (!strcmp(argv[i], "--progress")) progress_lines = 1;
        else if (!strcmp(argv[i], "--list")) list_only = 1;
        else if (!strcmp(argv[i], "--alt-polarity")) alt_polarity = 1;
        else if (i + 1 < argc && !strcmp(argv[i], "--pages")) pages_arg = argv[++i];
        else if (i + 1 < argc && !strcmp(argv[i], "--mem")) mem_override_mb = (size_t)num_arg("--mem (MB)", argv[++i], 1, INT_MAX);
        else if (i + 1 < argc && !strcmp(argv[i], "--threads")) threads = (int)num_arg("--threads", argv[++i], 1, 4096);
        else if (i + 1 < argc && !strcmp(argv[i], "--cycles")) C.cycles = (int32_t)num_arg("--cycles", argv[++i], 0, 250);
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    if (pages_arg && !linux_mode) { fprintf(stderr, "--pages needs --linux (classic mode always uses 4 KB pages)\n"); return 2; }
    if (mem_override_mb && !list_only && mem_override_mb > (size_t)(meminfo_kb("MemAvailable") >> 10)) {
        fprintf(stderr, "--mem: %zu MB is more than the available memory (%ld MB)\n", mem_override_mb, meminfo_kb("MemAvailable") >> 10);
        return 2;
    }
    if (!list_only) offer_lock_fix(argv);
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    nthreads = threads > 0 ? threads : linux_mode ? (int)ncpu : mt_threads(ncpu, (int32_t)(meminfo_kb("MemAvailable") >> 10));

    // If memory runs short, the kernel should kill this test, not the user's applications.
    // With file capabilities (setcap) the process is non-dumpable and /proc/self/* is owned by root,
    // so the write below fails; dumpable again, it works (ptrace still needs our capabilities).
    prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
    FILE *o = fopen("/proc/self/oom_score_adj", "w");
    if (o) { fputs("1000", o); fclose(o); }

    if (!C.name[0]) snprintf(C.name, sizeof C.name, "%s", argv[1]);
    pages_init();
    if (pages_arg && pages_parse(pages_arg)) return 2;
    atexit(thp_restore);
    signal(SIGTERM, on_sigint2);   // put the THP settings back when killed too
    signal(SIGHUP, on_sigint2);
    const char *term = getenv("TERM");
    tui = !list_only && isatty(1) && term && strcmp(term, "dumb");
    if (tui) { fputs("\033[?1049h\033[?25l\033[2J", stdout); atexit(restore_screen); }
    else {
        printf("memtest (MemTest: 4.0+1.0, %s mode)  config: %s\n", linux_mode ? "optimized" : "classic", C.name);
        if (C.cycles) printf("%d cycle(s)", C.cycles); else printf("endless cycles");
        printf(", %d steps per cycle, Ctrl+C to stop\n", C.nseq + 2);
        if (alt_polarity) printf("background pattern inverted on even cycles (--alt-polarity)\n");
        printf("sequence:");
        for (int i = 0; i < C.nseq; i++) printf(" %d", C.seq[i]);
        printf("\n");
        for (int t = 0; t < C.tests; t++)
            printf("test %2d: %s, block %d, %s\n", t, fn_name[C.test[t].func], C.test[t].block,
                   C.test[t].enable ? "enabled" : "disabled");
    }
    if (!tui) printf("memory lock: %s\n", lock_ok() ? "ok" : "missing");
    if (!tui) {   // every size the kernel offers; "current" = what memtest gets without changing anything
        char kb[16];
        printf("page sizes:");
        for (int i = 0; i <= nthp; i++) {
            int k = i < nthp ? thp_kb[i] : 4;
            printf("%s %s (%s%s)", i ? "," : "", kb_str(kb, k), page_rootless(k) ? "no root" : "root",
                   k == (page_usable ? page_usable : 4) ? ", current" : "");
        }
        printf("\n");
    }
    if (list_only) return 0;   // --list: config summary only, for the GUI
    if (!tui) {
        char kb[16];
        printf("page sizes, one per cycle:");
        for (int i = 0; i < npage; i++) printf("%s %s", i ? "," : "", kb_str(kb, page_kb[i]));
        printf(thp_root ? " (THP sizes switched as root, restored at exit)\n" : "\n");
    }
    signal(SIGINT, on_sigint);
    pthread_barrier_init(&bar, NULL, (unsigned)nthreads);
    pthread_t *tid = calloc(nthreads, sizeof *tid), ui;
    thr_step = calloc(nthreads, sizeof *thr_step);
    thr_swept = calloc(nthreads, sizeof *thr_swept);
    for (int i = 0; i < nthreads; i++) thr_step[i] = -2;
    long ce0 = 0, ue0 = 0;
    int edac = edac_counts(&ce0, &ue0);
    t_start = now();
    int ui_on = tui || progress_lines;
    if (ui_on) pthread_create(&ui, NULL, ui_loop, NULL);
    for (int i = 0; i < nthreads; i++)
        if (pthread_create(&tid[i], NULL, worker, (void *)(intptr_t)i)) {
            perror("pthread_create");
            return 3;
        }
    for (int i = 0; i < nthreads; i++) pthread_join(tid[i], NULL);
    if (ui_on) { ui_quit = 1; pthread_join(ui, NULL); }
    if (tui) {
        restore_screen();
        printf("memtest  %s  (%s mode)\n%s\n", C.name, linux_mode ? "optimized" : "classic", mem_line);
        long pr = printed;
        for (long i = pr > 8 ? pr - 8 : 0; i < pr; i++) printf("*** ERROR %s\n", err_ring[i % 8]);
    }

    long total = 0;
    for (int t = 0; t < 16; t++) {
        long n = atomic_load(&errs[t]);
        if (n) printf("  test %2d: %ld error(s)\n", t, n);
        total += n;
    }
    long ce = 0, ue = 0;
    if (edac && edac_counts(&ce, &ue) && (ce > ce0 || ue > ue0))
        printf("ECC: %ld corrected and %ld uncorrected memory error(s) during the run: the memory is not stable\n", ce - ce0, ue - ue0);
    if (alloc_failed)
        printf("aborted: could not allocate %zu MB of test memory per thread (%s)\n", thr_bytes >> 20, strerror(alloc_failed));
    printf("\n%s after %.1f min: %ld error(s)\n",
           total ? "FAILED" : alloc_failed ? "ABORTED" : stop ? "STOPPED by user" : "PASSED", (now() - t_start) / 60, total);
    return total ? 1 : alloc_failed ? 3 : stop ? 130 : 0;
}
#endif
