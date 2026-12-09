// Self-check of the kernels: SimpleTest's four passes, --alt-polarity and error location.
#include "kernels.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    const mt_global g = { 1, 2, 1, 64, 64, 0 };
    const mt_test t = { 0, 0, 0, 0, 100 };   // pattern mode 0: the first 48 bytes are the pass's base pattern
    const size_t n = 64 << 10;
    uint8_t *m = aligned_alloc(1 << 16, n);
    __m128i e, p0[3], p1[3];
    mt_loc l;

    // SimpleTest passes 4..1: the last one (pass 1) must use the next page's pattern, not the block's own
    assert(mt_simple(m, n, &t, &g, &e, NULL));
    base_pattern((uint32_t)(uintptr_t)m, 1, &g, p0);
    base_pattern((uint32_t)(uintptr_t)m + 4096, 1, &g, p1);
    assert(memcmp(p0, p1, sizeof p0) != 0);
    assert(memcmp(m, p1, 48) == 0);

    // --alt-polarity: RefreshStable writes the complement, and a check with the other polarity sees every bit
    mt_global inv = g;
    inv.invert = 1;
    mt_refresh_fill(m, n, &inv);
    assert(mt_refresh_verify(m, n, &inv, &e, NULL));
    assert(!mt_refresh_verify(m, n, &g, &e, NULL));
    uint64_t all[2];
    _mm_storeu_si128((__m128i *)all, e);
    assert(all[0] == ~0ull && all[1] == ~0ull);

    // error location: two flips in different lanes, found on the error path
    mt_refresh_fill(m, n, &g);
    m[5000] ^= 0x10;
    m[40000] ^= 1;
    assert(!mt_refresh_verify(m, n, &g, &e, &l));
    assert(l.scanned && l.first == 5000 / 16 * 16 && l.nbad == 2);
    free(m);
    puts("kernel_test: all checks passed");
    return 0;
}
