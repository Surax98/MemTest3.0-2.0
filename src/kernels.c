// MemTest: 4.0+1.0 test kernels. See kernels.h.
#include "kernels.h"
#include <xmmintrin.h>

#define LD(p)     _mm_load_si128((const __m128i *)(p))
#define ST(p, v)  _mm_store_si128((__m128i *)(p), (v))
#define PF(p)     _mm_prefetch((const char *)(p), _MM_HINT_NTA)

// bytes per "DIMM word"; doubled for 2+ channels that are not interleaved.
static uint32_t word_bytes(const mt_global *g)
{
    uint32_t w = g->width_bits >> 3;
    if ((int32_t)g->channels > 1 && g->interleave == 0) w <<= 1;
    return w;
}

static uint16_t rol16(uint16_t v) { return (uint16_t)(v << 1 | v >> 15); }

// 48-byte address-derived pattern.
// Lanes of p rotating left, then lanes of ~p: adjacent bus words are complements.
static void base_pattern(uint32_t a, int swap, const mt_global *g, __m128i x[3])
{
    uint16_t buf[64] = {0};
    uint32_t p = a >> 12;
    p += p >> 16;
    uint16_t dx = (uint16_t)p, ax = (uint16_t)~p;
    if (swap && !(a & 0x1000)) { uint16_t t = dx; dx = ax; ax = t; }
    uint32_t w = word_bytes(g), pos = 0;
    int32_t left = 0x18;
    do {
        for (uint32_t i = 0; i < (w >> 1); i++) {
            buf[(pos >> 1) + i] = dx;
            buf[((pos + w) >> 1) + i] = ax;
            dx = rol16(dx);
            ax = rol16(ax);
        }
        pos += 2 * w;
        left -= (int32_t)w;
    } while (left > 0 && pos + 2 * w <= sizeof buf);
    x[0] = _mm_loadu_si128((const __m128i *)buf);
    x[1] = _mm_loadu_si128((const __m128i *)buf + 1);
    x[2] = _mm_loadu_si128((const __m128i *)buf + 2);
    if (g->invert && !swap) {   // RefreshStable only: the complement, so every cell also holds the other polarity
        const __m128i ones = _mm_set1_epi32(-1);
        for (int i = 0; i < 3; i++) x[i] = _mm_xor_si128(x[i], ones);
    }
}

// Pattern Mode, applied before every chunk. Mode 1 uses the fixed
// constants below.
static void apply_mode(const mt_test *t, __m128i x[3], __m128i *x6)
{
    uint8_t m = (uint8_t)t->mode;
    if (m == 1) {
        const __m128i k1 = _mm_set_epi32(0x32f8, 0, 0, 0x3114);
        x[0] = _mm_xor_si128(x[0], k1);
        x[1] = _mm_xor_si128(x[1], k1);
        x[2] = _mm_xor_si128(x[2], k1);
        *x6 = _mm_set_epi32(0, 0, 0x3168, 0x3020);
    } else if (m == 2) {
        __m128i a = _mm_set1_epi32((int)t->p0), b = _mm_set1_epi32((int)t->p1);
        x[0] = _mm_add_epi32(_mm_mullo_epi16(x[0], a), x[2]);
        x[1] = _mm_mullo_epi16(a, x[0]);
        x[2] = _mm_mullo_epi16(x[2], x[0]);
        *x6 = _mm_mullo_epi16(b, x[0]);
    }
}

static uint32_t repeats(const mt_test *t, const mt_global *g)
{
    uint32_t r = (uint32_t)((uint8_t)t->time_pct * g->main_time) / 2000;
    return (int32_t)r > 0 ? r : 1;
}

_Thread_local atomic_ulong *mt_swept;
uint32_t mt_repeats(const mt_test *t, const mt_global *g) { return repeats(t, g); }

// Only the owning thread writes its counter: a relaxed load + store, no locked instruction.
static void swept(size_t n)
{
    if (mt_swept) atomic_store_explicit(mt_swept, atomic_load_explicit(mt_swept, memory_order_relaxed) + n, memory_order_relaxed);
}

static int has_err(__m128i e) { return _mm_movemask_epi8(_mm_cmpeq_epi8(e, _mm_setzero_si128())) != 0xffff; }

// Error path only: note a bad 16-byte lane.
static void locate(mt_loc *loc, const uint8_t *base, const uint8_t *p, __m128i d)
{
    if (!has_err(d)) return;
    size_t o = (size_t)(p - base);
    if (!loc->nbad || o < loc->first) loc->first = o;
    loc->nbad++;
}

// Compare 16 bytes at p with v into the error mask e; with a locator, also note where. The verify loops are
// always_inline and called with loc = NULL on the hot path, so the compiler drops the locator there.
#define CHK(p, v) do { __m128i d_ = _mm_xor_si128(LD(p), (v)); e = _mm_or_si128(e, d_); if (loc) locate(loc, base, (p), d_); } while (0)

// One verify round of SimpleTest: regenerate the walk and compare.
static inline __attribute__((always_inline)) __m128i simple_verify(uint8_t *base, uint8_t *end, uint32_t seed, const mt_test *t,
                                                                  const mt_global *g, uint32_t chunk, uint32_t lanes, uint8_t groups,
                                                                  uint8_t tail, uint32_t gap, uint32_t pf, mt_loc *loc)
{
    // Memory is unchanged between rounds, so C would let the compiler merge them: force every round to re-read.
    __asm__ __volatile__("" ::: "memory");
    __m128i e = _mm_setzero_si128(), x[3], x6 = _mm_setzero_si128();
    base_pattern(seed, 1, g, x);
    for (uint32_t k = lanes; k >= 1; k--) {
        uint8_t *p = base + (size_t)(k - 1) * chunk;
        do {
            apply_mode(t, x, &x6);
            uint8_t c = groups;
            do {
                PF(p + pf);
                CHK(p, x[0]);      x[0] = _mm_add_epi32(x[0], x6);
                CHK(p + 16, x[1]); x[1] = _mm_add_epi32(x[1], x6);
                CHK(p + 32, x[2]); x[2] = _mm_add_epi32(x[2], x6);
                p += 48;
            } while (--c);
            if (tail > 1) { CHK(p, x[1]); p += 16; }
            if (tail >= 1) { CHK(p, x[0]); p += 16; }
            p += gap;
        } while (p < end);
    }
    return e;
}

// SimpleTest.
int mt_simple(uint8_t *base, size_t size, const mt_test *t, const mt_global *g, __m128i *err, mt_loc *loc)
{
    if (size < 0x1000) return 0;
    uint8_t *end = base + size;
    uint32_t chunk = (word_bytes(g) * g->op_block) >> 3;
    uint8_t groups = (uint8_t)((chunk >> 4) / 3), tail = (uint8_t)((chunk >> 4) % 3);
    uint32_t gap = 0;
    if (t->parameter) {
        uint32_t e = t->parameter;
        if (g->interleave) e *= g->channels;
        e -= 1;
        if ((int32_t)e > 0) gap = e * chunk;
    }
    uint32_t lanes = chunk ? (gap + chunk) / chunk : 0, pf = (gap + chunk) << 3;
    uint32_t reads = repeats(t, g);

    for (uint32_t pass = 4; pass >= 1; pass--) {
        // base_pattern only uses address bits 12 and up: the pass goes there, or all four passes write the same data
        uint32_t seed = (uint32_t)(uintptr_t)base + (pass << 12);
        __m128i x[3], x6 = _mm_setzero_si128();
        base_pattern(seed, 1, g, x);
        for (uint32_t k = lanes; k >= 1; k--) {           // write
            uint8_t *p = base + (size_t)(k - 1) * chunk;
            do {
                apply_mode(t, x, &x6);
                uint8_t c = groups;
                do {
                    PF(p + pf);
                    ST(p, x[0]);      x[0] = _mm_add_epi32(x[0], x6);
                    ST(p + 16, x[1]); x[1] = _mm_add_epi32(x[1], x6);
                    ST(p + 32, x[2]); x[2] = _mm_add_epi32(x[2], x6);
                    p += 48;
                } while (--c);
                if (tail > 1) { ST(p, x[1]); p += 16; }
                if (tail >= 1) { ST(p, x[0]); p += 16; }
                p += gap;
            } while (p < end);
        }
        swept(size);
        for (uint32_t r = reads; r >= 1; r--) {           // verify, `reads` times
            __m128i e = simple_verify(base, end, seed, t, g, chunk, lanes, groups, tail, gap, pf, NULL);
            swept(size);
            if (has_err(e)) {
                *err = e;
                if (loc) {   // replay this round to find the bad lanes
                    *loc = (mt_loc){ 1, 0, 0 };
                    simple_verify(base, end, seed, t, g, chunk, lanes, groups, tail, gap, pf, loc);
                }
                return 0;
            }
        }
    }
    return 1;
}

// RefreshStable: per-4K-page pattern, written once, verified later.
int mt_refresh_fill(uint8_t *base, size_t size, const mt_global *g)
{
    if (size < 0x1000) return 0;
    for (uint8_t *p = base; p < base + size;) {
        __m128i x[3];
        base_pattern((uint32_t)(uintptr_t)p, 0, g, x);
        for (int i = 0; i < 0x55; i++, p += 48) {
            PF(p + 0x400);
            ST(p, x[0]); ST(p + 16, x[1]); ST(p + 32, x[2]);
        }
        ST(p, x[0]); p += 16;
    }
    swept(size);
    return 1;
}

static inline __attribute__((always_inline)) __m128i refresh_scan(uint8_t *base, size_t size, const mt_global *g, mt_loc *loc)
{
    __m128i e = _mm_setzero_si128();
    for (uint8_t *p = base; p < base + size;) {
        __m128i x[3];
        base_pattern((uint32_t)(uintptr_t)p, 0, g, x);
        for (int i = 0; i < 0x55; i++, p += 48) {
            PF(p + 0x400);
            CHK(p, x[0]);
            CHK(p + 16, x[1]);
            CHK(p + 32, x[2]);
        }
        CHK(p, x[0]); p += 16;
    }
    return e;
}

int mt_refresh_verify(uint8_t *base, size_t size, const mt_global *g, __m128i *err, mt_loc *loc)
{
    if (size < 0x1000) return 0;
    __m128i e = refresh_scan(base, size, g, NULL);
    swept(size);
    if (!has_err(e)) return 1;
    *err = e;
    if (loc) {   // re-read the range to find the bad lanes
        *loc = (mt_loc){ 1, 0, 0 };
        refresh_scan(base, size, g, loc);
    }
    return 0;
}

// "Block Mirror": swap mirrored positions; a full pass leaves data unchanged.
int mt_mirror(uint8_t *base, size_t size, const mt_test *t, const mt_global *g)
{
    if (size < 0x1000) return 0;
    size &= ~(size_t)127;
    uint8_t *end = base + size;
    for (uint32_t r = repeats(t, g); r >= 1; r--) {
        if (t->parameter == 2) {
            size_t h = size >> 1;
            uint8_t *a = base, *b = base + h;
            for (size_t n = size >> 6; n; n--, a += 32, b -= 32) {
                PF(a + 0x400); PF(b - 0x400);
                __m128i x0 = LD(a), x1 = LD(a + 16), x2 = LD(a + h), x3 = LD(a + h + 16);
                __m128i x4 = LD(b - 32), x5 = LD(b - 16), x6 = LD(b + h - 32), x7 = LD(b + h - 16);
                PF(a + h + 0x400); PF(b + h - 0x400);
                ST(b - 32, x0); ST(b - 16, x1); ST(b + h - 32, x2); ST(b + h - 16, x3);
                ST(a, x4); ST(a + 16, x5); ST(a + h, x6); ST(a + h + 16, x7);
            }
        } else if (t->parameter == 3) {
            size_t s = ((uint32_t)size / 3) & ~127u;
            uint8_t *a = base, *b = base + s;
            for (size_t n = s >> 4; n; n--, a += 16, b -= 16) {
                PF(a + 0x400); PF(b - 0x400);
                __m128i x0 = LD(a), x1 = LD(a + s), x2 = LD(a + 2 * s);
                __m128i x4 = LD(b - 16), x5 = LD(b + s - 16), x6 = LD(b + 2 * s - 16);
                ST(b - 16, x0); ST(b + s - 16, x1); ST(b + 2 * s - 16, x2);
                ST(a, x4); ST(a + s, x5); ST(a + 2 * s, x6);
            }
        } else if (t->parameter == 4) {
            size_t q = size >> 2;
            uint8_t *a = base, *b = base + q;
            for (size_t n = size >> 6; n; n--, a += 16, b -= 16) {
                PF(a + 0x400); PF(b - 0x400);
                __m128i x0 = LD(a), x1 = LD(a + q), x2 = LD(a + 2 * q), x3 = LD(a + 3 * q);
                __m128i x4 = LD(b - 16), x5 = LD(b + q - 16), x6 = LD(b + 2 * q - 16), x7 = LD(b + 3 * q - 16);
                ST(b - 16, x0); ST(b + q - 16, x1); ST(b + 2 * q - 16, x2); ST(b + 3 * q - 16, x3);
                ST(a, x4); ST(a + q, x5); ST(a + 2 * q, x6); ST(a + 3 * q, x7);
            }
        } else {
            uint8_t *a = base, *b = end - 64;
            for (size_t n = size >> 6; n; n--, a += 64, b -= 64) {
                PF(a + 0x400); PF(b - 0x400);
                __m128i x0 = LD(a), x1 = LD(a + 16), x2 = LD(a + 32), x3 = LD(a + 48);
                __m128i x4 = LD(b), x5 = LD(b + 16), x6 = LD(b + 32), x7 = LD(b + 48);
                ST(b, x3); ST(b + 16, x2); ST(b + 32, x1); ST(b + 48, x0);
                ST(a, x7); ST(a + 16, x6); ST(a + 32, x5); ST(a + 48, x4);
            }
        }
        swept(size);
    }
    return 1;
}

static void swap64(uint8_t *a, uint8_t *b)
{
    __m128i x0 = LD(a), x1 = LD(a + 16), x2 = LD(a + 32), x3 = LD(a + 48);
    __m128i x4 = LD(b), x5 = LD(b + 16), x6 = LD(b + 32), x7 = LD(b + 48);
    ST(b, x0); ST(b + 16, x1); ST(b + 32, x2); ST(b + 48, x3);
    ST(a, x4); ST(a + 16, x5); ST(a + 32, x6); ST(a + 48, x7);
}

// "Block Mirror:128": swap mirrored 128-byte lines, interleaved by Parameter.
int mt_mirror128(uint8_t *base, size_t size, const mt_test *t, const mt_global *g)
{
    if (size < 0x1000) return 0;
    size &= ~(size_t)255;
    uint8_t *end = base + size;
    uint32_t gap = 0;
    if ((int32_t)t->parameter > 0) {
        gap = (t->parameter * 128) & ~127u;
        if ((int32_t)gap >= (int32_t)(size >> 2)) gap = (uint32_t)(size >> 2);
    }
    uint32_t stride = gap + 128, lanes = stride / 128, pf = stride << 3;
    for (uint32_t r = repeats(t, g); r >= 1; r--) {
        for (uint32_t k = lanes; k >= 1; k--) {
            uint8_t *a = base + (size_t)(k - 1) * 128, *b = end - (size_t)(k - 1) * 128;
            do {
                PF(a + pf); PF(b - pf);
                swap64(a, b - 128);
                PF(a + pf + 64); PF(b - pf - 64);
                swap64(a + 64, b - 64);
                a += stride;
                b -= stride;
            } while (a < end);
        }
        swept(size);
    }
    return 1;
}
