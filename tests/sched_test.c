// Self-check of the scheduler: sizing formulas, block sizes, and that injected bit
// flips are caught and attributed to the right test. usage: sched_test <Absolut cfg>
#define MEMTEST_NO_MAIN
#include "memtest.c"
#include <assert.h>

int main(int argc, char **argv)
{
    assert(argc == 2);
    load_cfg(argv[1]);                                    // Absolut: window 1024, gran 16, reserve 256
    assert(C.nseq == 31 && C.seq[0] == 1 && C.seq[30] == 15);

    // 64 GB box, 60000 MB free, 32 CPUs: 60000/896 -> 66 processes of 896 MB (classic mode)
    assert(mt_threads(32, 60000) == 66);
    assert(mt_threads(32, 16000) == 32);
    assert(mt_mb_per_thread(66, 60000, 65536L * 1024, 1) == 896);
    assert(mt_mb_per_thread(32, 60000, 65536L * 1024, 1) == 1024);       // capped at the window
    assert(mt_mb_per_thread(32, 60000, 65536L * 1024, 0) == 1024);
    assert(mt_mb_per_thread(66, 2000, 65536L * 1024, 1) == 112);         // floor: total/8 = 8192 MB / 66

    size_t W = 896u << 20;
    test_cfg t = C.test[1];
    assert(block_bytes(&t, W) == 4u << 20);
    t.block = 0; assert(block_bytes(&t, W) == W);
    t.block = 2; assert(block_bytes(&t, W) == (896u / 3 / 16 * 16) << 20);
    t.block = 4096; assert(block_bytes(&t, W) == 1u << 20);              // 4096 << 20 wraps to 0 -> 1 MB
    t.block = 3000; assert(block_bytes(&t, W) == W);                     // wraps negative -> whole window
    t.block = 1; assert(block_bytes(&t, 8u << 20) == 8u << 20);           // smaller than one granule

    // error path on a 64 MB window, kernels at minimum repetitions
    C.g.main_time = 1;
    size_t n = 64u << 20;
    uint8_t *m = aligned_alloc(1 << 21, n);
    // progress model: in every step the kernels sweep exactly the bytes step_cost predicts (no step ends early or late)
    atomic_ulong sw = 0;
    mt_swept = &sw;
    for (int s = -1; s <= C.nseq; s++) {
        sw = 0;
        run_item(s, m, n, 0, m);
        assert((double)sw == step_cost(s, n) && sw > 0);
    }
    mt_swept = NULL;
    for (int t = 0; t < 16; t++) assert(errs[t] == 0);

    run_item(-1, m, n, 0, m);
    m[12345] ^= 4;                                         // retention error before a SimpleTest
    run_step(1, m, n, 0, m);
    assert(errs[0] == 1 && errs[1] == 0);                  // booked on test 0, then refilled
    m[n - 77] ^= 1;                                        // error before a MirrorMove128 step
    run_step(3, m, n, 0, m);
    assert(errs[3] == 1);                                  // caught by the refresh check after the mirror
    run_step(4, m, n, 0, m);                               // MirrorMove: preserves data, no new errors
    run_step(15, m, n, 0, m);
    run_item(C.nseq, m, n, 0, m);
    assert(errs[0] == 1 && errs[3] == 1 && errs[4] == 0 && errs[15] == 0);

    // Linux mode: 64 MB in 24 MB blocks = 24 + 40, so the 16 MB tail is tested too (classic: 24 + 24, as TM5)
    linux_mode = 1;
    int32_t blk = C.test[1].block;
    C.test[1].block = 24;
    m[n - 77] ^= 2;
    run_step(1, m, n, 0, m);
    assert(errs[0] == 2);                                  // the refresh check before SimpleTest saw the tail
    C.test[1].block = blk;
    linux_mode = 0;

    // BlockMove is not implemented: it must be skipped, not booked as memory errors on healthy RAM
    char path[] = "/tmp/sched_test_XXXXXX";
    FILE *f = fdopen(mkstemp(path), "w");
    fputs("[Main Section]\nTests=2\nTest Sequence=1\n[Test0]\nFunction=RefreshStable\n[Test1]\nFunction=BlockMove\n", f);
    fclose(f);
    load_cfg(path);
    unlink(path);
    assert(!C.test[1].enable);
    run_item(-1, m, n, 0, m);
    run_step(1, m, n, 0, m);
    assert(errs[1] == 0);
    free(m);
    puts("sched_test: all checks passed");
    return 0;
}
