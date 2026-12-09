// MemTest: 4.0+1.0 test kernels (SSE2): address-derived patterns, SimpleTest, RefreshStable, mirror tests.
#pragma once
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <emmintrin.h>

typedef struct {            // [Global Memory Setup] + [Main Section] Time (%)
    uint32_t main_time;     // cfg+0x48
    uint32_t channels;      // cfg+0x70
    uint32_t interleave;    // cfg+0x74
    uint32_t width_bits;    // cfg+0x78
    uint32_t op_block;      // cfg+0x7c
    uint32_t invert;        // --alt-polarity: RefreshStable writes the complement (set on even cycles)
} mt_global;

typedef struct {            // [TestN]
    uint32_t mode, p0, p1;  // Pattern Mode / Param0 / Param1  (ctx+0x30..0x38)
    uint32_t parameter;     // Parameter                       (ctx+0x3c)
    uint32_t time_pct;      // Time (%), 0..255                 (ctx+0x44)
} mt_test;

// Where a failing check failed, found by re-reading the block on the error path only.
typedef struct {
    int scanned;            // 1: the block was re-read
    size_t first, nbad;     // offset in the block of the first bad 16-byte lane, bad lanes (0: not repeatable)
} mt_loc;

// Progress: when set, the kernels add the bytes of every full sweep (write pass, verify round, mirror round) to
// this thread's counter. Once per sweep of a whole block, never in the inner loops.
extern _Thread_local atomic_ulong *mt_swept;
uint32_t mt_repeats(const mt_test *t, const mt_global *g);   // verify / mirror rounds per call

// Return: 1 = pass, 0 = data error (mask filled, `loc` too if given) or invalid block.
int mt_simple(uint8_t *base, size_t size, const mt_test *t, const mt_global *g, __m128i *err, mt_loc *loc);
int mt_refresh_fill(uint8_t *base, size_t size, const mt_global *g);
int mt_refresh_verify(uint8_t *base, size_t size, const mt_global *g, __m128i *err, mt_loc *loc);
int mt_mirror(uint8_t *base, size_t size, const mt_test *t, const mt_global *g);
int mt_mirror128(uint8_t *base, size_t size, const mt_test *t, const mt_global *g);
