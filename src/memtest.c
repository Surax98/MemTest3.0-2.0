// memtest: MemTest1.0+4.0, a multi-threaded RAM stability tester for Linux. Kernels in kernels.c.
// Default (classic) mode: thread count and memory sizing as 32-bit worker processes would need.
// --linux: same tests and order; one thread per CPU, all free memory, locked, 2 MB pages.
// usage: memtest <config.cfg> [--linux] [--cycles N] [--threads N] [--mem MB]
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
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
        if (C.test[t].enable && C.test[t].func == F_BLOCKMOVE)
            fprintf(stderr, "warning: [Test%d] BlockMove is not implemented and always reports failure\n", t);
    C.g = (mt_global){ (uint32_t)C.time, (uint32_t)C.channels, (uint32_t)C.interleave, (uint32_t)C.width, (uint32_t)C.opblock };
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
static volatile sig_atomic_t stop;
static atomic_long errs[16], printed;
static int cur_cycle, tui;
static double t_start, t_cycle, prev_cycle;
static char mem_line[200], page_line[160], note[200], err_ring[8][160];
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

static void report(int t, int th, size_t off, __m128i e)
{
    uint32_t m[4];
    char tb[16];
    _mm_storeu_si128((__m128i *)m, e);
    atomic_fetch_add(&errs[t], 1);
    long k = atomic_fetch_add(&printed, 1);
    pthread_mutex_lock(&ui_lock);
    snprintf(err_ring[k % 8], sizeof err_ring[0], "%s  test %d, cycle %d, thread %d, +%zu MB, xor mask %08x%08x%08x%08x",
             hms(tb, now() - t_start), t, cur_cycle, th, off >> 20, m[3], m[2], m[1], m[0]);
    if (!tui && k < 100) { printf("*** ERROR %s\n", err_ring[k % 8]); fflush(stdout); }
    pthread_mutex_unlock(&ui_lock);
}

// ---------------------------------------------------------------- one test step on one window
static int refresh_on(void) { return C.test[0].enable != 0; }

static int kernel(const test_cfg *T, uint8_t *a, size_t n, __m128i *e)
{
    *e = _mm_setzero_si128();
    switch (T->func) {
    case F_SIMPLE: return mt_simple(a, n, &T->t, &C.g, e);
    case F_REFRESH: return mt_refresh_verify(a, n, &C.g, e);
    case F_MIRROR: return mt_mirror(a, n, &T->t, &C.g);
    case F_MIRROR128: return mt_mirror128(a, n, &T->t, &C.g);
    default: return 0;                         // BlockMove: not implemented, 0 = failure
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
    do {
        size_t off = (size_t)(a - base);
        if (keep) {
            if (!kernel(T, a, blk, &e)) report(t, th, off, e);
            if (!mt_refresh_verify(a, blk, &C.g, &e)) { report(t, th, off, e); mt_refresh_fill(a, blk, &C.g); }
        } else {
            if (refresh_on() && !mt_refresh_verify(a, blk, &C.g, &e)) { report(0, th, off, e); mt_refresh_fill(a, blk, &C.g); }
            if (t) {
                if (!kernel(T, a, blk, &e)) report(t, th, off, e);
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
    if (step < 0) { if (refresh_on()) mt_refresh_fill(w, wsz, &C.g); }
    else if (step == C.nseq) { if (refresh_on() && !mt_refresh_verify(w, wsz, &C.g, &e)) report(0, th, (size_t)(w - base), e); }
    else run_step(C.seq[step], w, wsz, th, base);
}

// ---------------------------------------------------------------- shared runner state
static int nthreads;
static size_t mem_override_mb;
static pthread_barrier_t bar;
static int cont = 1;
static atomic_int last_done = -2, *thr_step;   // last step all threads finished; step each thread is on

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
    if (pthread_barrier_wait(&bar) == PTHREAD_BARRIER_SERIAL_THREAD)
        cont = !stop && !(C.cycles && cycle >= C.cycles);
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
static int linux_mode;
static size_t thr_bytes, win_bytes;
static atomic_int step_done[34];   // threads finished per step; the last one prints progress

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
}

static void *worker(void *arg)
{
    int th = (int)(intptr_t)arg;
    for (int cycle = 1;; cycle++) {
        if (th == 0) {
            if (cycle > 1) prev_cycle = now() - t_cycle;
            cur_cycle = cycle;
            last_done = -2;
            size_cycle(cycle);
            for (int i = 0; i < 34; i++) step_done[i] = 0;
        }
        thr_step[th] = -2;
        pthread_barrier_wait(&bar);
        uint8_t *m = mmap(NULL, thr_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) { perror("mmap"); exit(3); }
        if (linux_mode) madvise(m, thr_bytes, MADV_HUGEPAGE);
        populate(m, thr_bytes, th == 0 && cycle == 1);
        if (pthread_barrier_wait(&bar) == PTHREAD_BARRIER_SERIAL_THREAD) {
            if (linux_mode) {
                FILE *f = fopen("/proc/self/smaps_rollup", "r");
                char l[128];
                long huge = 0;
                while (f && fgets(l, sizeof l, f)) sscanf(l, "AnonHugePages: %ld", &huge);
                if (f) fclose(f);
                INFO(page_line, "%.0f%% on 2 MB pages%s", 100.0 * (double)(huge << 10) / ((double)thr_bytes * nthreads),
                     huge ? "" : " (enable THP: echo madvise > /sys/kernel/mm/transparent_hugepage/enabled)");
            }
            t_cycle = now();
        }
        pthread_barrier_wait(&bar);
        for (int s = -1; s <= C.nseq && !stop; s++) {
            thr_step[th] = s;
            for (size_t o = 0; o < thr_bytes && !stop; o += win_bytes) run_item(s, m + o, win_bytes, th, m);
            if (atomic_fetch_add(&step_done[s + 1], 1) == nthreads - 1) progress(s);
        }
        munmap(m, thr_bytes);
        if (!next_cycle(cycle)) break;
    }
    return NULL;
}

// ---------------------------------------------------------------- terminal view
static volatile int ui_quit;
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
    P("\033[H\033[1;7m MemTest1.0+4.0 \033[0m \033[1m%s\033[0m   %s mode\033[K\n",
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

// --progress (plain mode, for the GUI): every second, the step each thread is on (-2 = allocating)
// and the error count per test.
static int progress_lines;
static void print_threads(void)
{
    char b[4096];
    int n = snprintf(b, sizeof b, "threads");
    for (int i = 0; i < nthreads && n < (int)sizeof b - 8; i++) n += snprintf(b + n, sizeof b - n, " %d", (int)thr_step[i]);
    puts(b);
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
    (void)s;
    if (tui && write(1, screen_off, sizeof screen_off - 1) < 0) _exit(130);
    _exit(130);
}
static void on_sigint(int s) { (void)s; stop = 1; signal(SIGINT, on_sigint2); }

#ifndef MEMTEST_NO_MAIN
int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <config.cfg> [--linux] [--cycles N] [--threads N] [--mem MB] [--progress] [--list]\n", argv[0]);
        return 2;
    }
    load_cfg(argv[1]);
    int threads = 0, list_only = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--linux")) linux_mode = 1;
        else if (!strcmp(argv[i], "--progress")) progress_lines = 1;
        else if (!strcmp(argv[i], "--list")) list_only = 1;
        else if (i + 1 < argc && !strcmp(argv[i], "--mem")) mem_override_mb = strtoul(argv[++i], NULL, 10);
        else if (i + 1 < argc && !strcmp(argv[i], "--threads")) threads = atoi(argv[++i]);
        else if (i + 1 < argc && !strcmp(argv[i], "--cycles")) C.cycles = atoi(argv[++i]);
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    nthreads = threads > 0 ? threads : linux_mode ? (int)ncpu : mt_threads(ncpu, (int32_t)(meminfo_kb("MemAvailable") >> 10));

    // If memory runs short, the kernel should kill this test, not the user's applications.
    FILE *o = fopen("/proc/self/oom_score_adj", "w");
    if (o) { fputs("1000", o); fclose(o); }

    if (!C.name[0]) snprintf(C.name, sizeof C.name, "%s", argv[1]);
    const char *term = getenv("TERM");
    tui = !list_only && isatty(1) && term && strcmp(term, "dumb");
    if (tui) { fputs("\033[?1049h\033[?25l\033[2J", stdout); atexit(restore_screen); }
    else {
        printf("memtest (MemTest1.0+4.0, %s mode)  config: %s\n", linux_mode ? "optimized" : "classic", C.name);
        if (C.cycles) printf("%d cycle(s)", C.cycles); else printf("endless cycles");
        printf(", %d steps per cycle, Ctrl+C to stop\n", C.nseq + 2);
        printf("sequence:");
        for (int i = 0; i < C.nseq; i++) printf(" %d", C.seq[i]);
        printf("\n");
        for (int t = 0; t < C.tests; t++)
            printf("test %2d: %s, block %d, %s\n", t, fn_name[C.test[t].func], C.test[t].block,
                   C.test[t].enable ? "enabled" : "disabled");
    }
    if (list_only) return 0;   // --list: config summary only, for the GUI
    signal(SIGINT, on_sigint);
    pthread_barrier_init(&bar, NULL, (unsigned)nthreads);
    pthread_t *tid = calloc(nthreads, sizeof *tid), ui;
    thr_step = calloc(nthreads, sizeof *thr_step);
    for (int i = 0; i < nthreads; i++) thr_step[i] = -2;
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
    printf("\n%s after %.1f min: %ld error(s)\n", total ? "FAILED" : stop ? "STOPPED by user" : "PASSED",
           (now() - t_start) / 60, total);
    return total ? 1 : stop ? 130 : 0;
}
#endif
