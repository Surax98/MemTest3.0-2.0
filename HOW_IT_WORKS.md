# How MemTest: 4.0+1.0 works

An in-depth look at the tester: what it runs, in what order, on which memory, and how it finds errors.
For install and usage, see the [README](README.md). Line references point at `src/memtest.c` unless noted.

1. [Big picture](#1-big-picture)
2. [Source map](#2-source-map)
3. [Config files](#3-config-files)
4. [A run, start to finish](#4-a-run-start-to-finish)
5. [Memory sizing: threads, windows, blocks](#5-memory-sizing-threads-windows-blocks)
6. [Page sizes and THP switching](#6-page-sizes-and-thp-switching)
7. [The schedule: cycles, steps, blocks](#7-the-schedule-cycles-steps-blocks)
8. [The test kernels](#8-the-test-kernels)
9. [Error detection and reporting](#9-error-detection-and-reporting)
10. [Stopping, signals, exit codes](#10-stopping-signals-exit-codes)
11. [Output protocol (for scripts and the GUI)](#11-output-protocol-for-scripts-and-the-gui)
12. [The GUI](#12-the-gui)
13. [Privileges: memory locking and root](#13-privileges-memory-locking-and-root)
14. [Self-test](#14-self-test)
15. [Known limits](#15-known-limits)

---

## 1. Big picture

memtest is a Linux port of the MemTest 1.0 / TestMem5 (TM5) style of RAM stress testing: it reads the same
`.cfg` files, runs the same test functions in the same order, and sizes memory the same way, but as one
64-bit process with one thread per worker instead of many 32-bit Windows processes.

The core idea:

- **Every byte under test always holds a known pattern.** Test 0 (`RefreshStable`) writes an
  address-derived background pattern into all test memory at the start of each cycle.
- **Tests work one block at a time.** Before a test touches a block, the background pattern in it is
  verified (did anything decay or get corrupted while it sat there?). The test then hammers the block with
  its own patterns and checks them, and finally the background pattern is written back.
- **The config's Test Sequence** decides which tests run, in what order, and how often; the whole sequence
  is one **cycle**. Each cycle reallocates the memory, and on Linux mode can use a different page size.
- Errors are detected by XOR-ing what was read against what was expected, and are reported with the test,
  cycle, thread, block offset and the mask of flipped bits.

## 2. Source map

| File | Role |
| --- | --- |
| `src/memtest.c` | CLI: config parser, memory sizing, page-size rotation, scheduler, worker threads, terminal UI, `--serve` root helper, `main` |
| `src/kernels.c` / `kernels.h` | The SSE2 test kernels: pattern generator, `SimpleTest`, `RefreshStable` fill/verify, `MirrorMove`, `MirrorMove128` |
| `gui/main.cpp` | Qt6 front end. Contains no test logic: it runs the `memtest` binary and parses its output |
| `configs/*.cfg` | Test configurations by their authors (anta777, 1usmus, LMhz, serj) |
| `tests/sched_test.c` | Self-check: `#include`s `memtest.c` and asserts sizing, block sizes and error attribution |
| `BUGS.md` | Audit ledger of found and fixed bugs |
| `aur/` | Arch package (`post_install` applies the memory-lock capability) |

## 3. Config files

INI-style, parsed by `load_cfg()`. Unknown keys and sections (e.g. `[Window Position]`, `Language`) are
ignored. Numbers are hex if they start with `0x`, end in `h`, or contain hex letters; otherwise decimal.
An out-of-range value prints a warning and falls back to the default.

### `[Main Section]` and `[Global Memory Setup]`

| Key | Default | Range | Used for |
| --- | --- | --- | --- |
| `Config Name` | file path | text | Title shown in the UI |
| `Cores` | 0 | 0–256 | Classic mode worker count; `0` = automatic (§5) |
| `Tests` | 6 | 2–16 | How many `[TestN]` sections count; tests ≥ this are ignored |
| `Time (%)` | 100 | 0–10000 | Global time scale: multiplies every test's repetitions (§8) |
| `Cycles` | 3 | 0–250 | Cycles to run, `0` = endless; `--cycles` overrides |
| `Test Sequence` | `6,12,14,2,15,10,5,1,4,3,0,13,9,7,8,1,11` | ≤ 32 entries | Order of tests in a cycle; the first entry ≥ 16 ends the list |
| `Channels` | 2 | 1–3 | Pattern geometry (§8.1) and SimpleTest stride |
| `Interleave Type` | 1 | 0–1 | `0` = channels not interleaved: a "DIMM word" is twice as wide |
| `Single DIMM width, bits` | 64 | 64 only | Bus word width |
| `Operation Block, byts` | 64 | 64 only | SimpleTest chunk size factor |
| `Testing Window Size (Mb)` | 1024 | 512–1536 | Max memory per window (one 32-bit worker's share in the original) |
| `Lock Memory Granularity (Mb)` | 16 | 1–512 | All memory sizes are rounded down to this |
| `Reserved Memory for Windows (Mb)` | 128 | 0–1024 | Classic mode: memory left free for the OS |
| `Capable`, `Debug Level` | | | Parsed, not used |

### `[Test0]` … `[Test15]`

| Key | Meaning |
| --- | --- |
| `Enable` | `0` skips the test wherever it appears in the sequence |
| `Function` | `RefreshStable`, `SimpleTest`, `MirrorMove`, `MirrorMove128` (`BlockMove` is not implemented: warned and disabled) |
| `Time (%)` | 0–255, per-test repetition weight (§8) |
| `Pattern Mode`, `Pattern Param0`, `Pattern Param1` | SimpleTest pattern variant (§8.2) |
| `Parameter` | Function-specific: SimpleTest stride, MirrorMove split, MirrorMove128 interleave |
| `Test Block Size (Mb)` | `0`–`3`: window / (n+1) (so `0` = the whole window); otherwise MB, capped at the window |

Validation: Test 0, if enabled, **must** be `RefreshStable` (it is the background pattern); every enabled
test needs a `Function`. Anything else exits with code 2.

## 4. A run, start to finish

`main()`:

1. `--serve` → become the GUI's root helper (§13) and do nothing else.
2. `load_cfg()`, parse options (`--linux`, `--cycles`, `--threads`, `--mem`, `--pages`, `--alt-polarity`, `--progress`, `--list`).
3. `offer_lock_fix()`: if memory can't be locked and stdin/stdout are a terminal, offer `sudo setcap` and re-exec (§13).
4. Thread count: `--threads`, else one per online CPU (`--linux`), else `mt_threads()` (classic, §5).
5. Set `oom_score_adj = 1000` (after `PR_SET_DUMPABLE`, so it also works with file capabilities): if RAM
   runs out, the kernel kills memtest, not your applications.
6. `pages_init()` discovers page sizes (§6); `--pages` overrides the rotation. `atexit` + `SIGTERM`/`SIGHUP`
   handlers put the THP settings back.
7. Print the header (plain mode) or switch to the alternate screen (terminal UI). `--list` stops here.
8. Start the UI thread (terminal redraw every 0.5 s, or `--progress` lines every 1 s) and the worker threads.
9. Join the workers, print the per-test error summary and `PASSED` / `FAILED` / `STOPPED by user`.

Each **worker** (`worker()`) loops over cycles:

```
thread 0: size this cycle (§5), pick and enable this cycle's page size (§6)
barrier
every thread: mmap its memory, madvise(HUGEPAGE or NOHUGEPAGE), mlock (or memset if mlock fails)
barrier (one thread logs how much memory actually got the requested page size)
barrier
for step = -1 (fill), 0 .. nseq-1 (Test Sequence), nseq (final verify):
    for each window of this thread's memory: run_item(step, window)
    the last thread to finish a step prints the progress line
munmap
barrier: one thread decides whether another cycle runs (not stopped, cycle limit not reached)
```

Threads don't share memory and only meet at cycle boundaries, so a fast thread can be several steps ahead
of a slow one inside a cycle (the UI shows "slowest thread on step X, fastest on step Y").

## 5. Memory sizing: threads, windows, blocks

Memory is cut into three levels: **thread** memory → **windows** (≤ `Testing Window Size`) → **blocks**
(the unit a test works on and the unit errors are reported in).

"Available" memory is `MemAvailable` from `/proc/meminfo`, read until it holds still for 10 reads 20 ms apart
(`stable_avail_mb()`, gives up after ~2 s), because freshly freed memory takes a moment to show up.

### Linux mode (`--linux`)

- Threads = online CPUs.
- Per thread: `(available − 1024 MB) / threads`, rounded down to the granularity. `--mem` replaces the
  available figure.
- Each thread's memory is split into the fewest equal windows that are each ≤ `Testing Window Size`.
  This keeps block sizes like `window/3` meaning what the config author intended.

### Classic mode (default)

Reproduces how the original sized its 32-bit worker processes (`mt_threads()`, `mt_mb_per_thread()`):

- Workers = `available / (7/8 × window)` with `Cores=0`, at least one per CPU, at most 256, and at most
  `(7/8 × available) / (2 × granularity)`. Big-RAM machines get more workers than CPUs.
- Per worker: `available − reserve`, where the reserve is `Reserved Memory for Windows`, raised to
  `min(total/16 + 256, total/2, 1024)` MB when there is no swap; never less than `total/8` in total; divided
  by the workers, capped at one window, rounded down to the granularity.
- One window per worker. Always 4 KB pages.

Example (from the self-test): 64 GB box, 60000 MB free, 32 CPUs, Absolut config → 66 workers × 896 MB.

### Blocks (`block_bytes()`)

| `Test Block Size` | Block |
| --- | --- |
| `0` | whole window |
| `1`, `2`, `3` | window / 2, / 3, / 4, rounded down to the granularity |
| ≥ 4 | that many MB, capped at the window |

Every block is rounded down to 4 KB. A window is processed block by block. In classic mode a remainder
smaller than one block is not covered by that test, as in TM5; in Linux mode the last block takes it
(e.g. 64 MB in 24 MB blocks = 24 + 40 MB).

## 6. Page sizes and THP switching

The page size changes which physical addresses end up next to each other and how the TLB and page walks
behave, so errors that need a particular mapping show up when sizes rotate.

- **Classic mode:** always 4 KB.
- **Linux mode:** one page size per cycle, rotating through the list (`pages_cycle()`).
  - 4 KB cycles use `MADV_NOHUGEPAGE`; larger sizes use `MADV_HUGEPAGE`, and the kernel picks the
    largest enabled Transparent Huge Page size.
  - **Without root:** rotate between the size the kernel gives now (usually 2 MB) and 4 KB.
  - **As root:** every size in `/sys/kernel/mm/transparent_hugepage/hugepages-*kB` is used, largest first
    with 4 KB second (e.g. 2 MB → 4 KB → 1 MB → 512 KB → … → 16 KB). A program can't request a specific
    multi-size THP (mTHP), so for each cycle memtest sets that size's `enabled` to `madvise` and all others
    to `never`. The original settings are saved first and restored on 4 KB cycles, at exit, on `SIGTERM`/
    `SIGHUP`, and on a second Ctrl+C (not after `SIGKILL`).
  - Kernels before 6.8 have no per-size switches: only the top-level `enabled` (PMD size) is used.
  - Only one root memtest switches THP at a time: it holds `flock` on `/run/memtest-thp.lock`. A second one
    only uses the sizes it gets without switching.
- After allocation, memtest reports what fraction of memory really got the requested size: `AnonHugePages`
  from `/proc/self/smaps_rollup` for the PMD size, or the change in that size's `stats/nr_anon` for mTHP.

`--pages 2m,64k,4k` picks the sizes explicitly; sizes that need switching are refused without root.

## 7. The schedule: cycles, steps, blocks

A cycle is `nseq + 2` steps (`run_item()`):

| Step | What runs on each window |
| --- | --- |
| `-1` fill | `RefreshStable` fill of the whole window (if Test 0 is enabled) |
| `0 … nseq-1` | `run_step(Test Sequence[i])` |
| `nseq` final verify | `RefreshStable` verify of the whole window; errors are booked on Test 0 |

`run_step()` walks the window block by block. What it does per block depends on whether the test
destroys the data in the block:

**Destructive tests** (`SimpleTest`; also Test 0 when it appears in the sequence):

1. Verify the background pattern. A mismatch is booked on **Test 0** (data changed while nobody was
   touching it: retention, refresh, or disturbance from neighbouring blocks), and the block is refilled.
2. Run the test kernel (unless this is Test 0 itself). A mismatch is booked on this test.
3. Write the background pattern back.

**Data-preserving tests** (`MirrorMove`, `MirrorMove128`; skipped if Test 0 is disabled):

1. Run the kernel: it shuffles the background pattern around and back again.
2. Verify the background pattern. A mismatch is booked on **this test** (the data didn't survive the
   moves), and the block is refilled.

The stop flag is checked after every block, so Ctrl+C reacts within one block.

## 8. The test kernels

All kernels (`src/kernels.c`) work on 16-byte SSE2 registers with aligned loads/stores and
non-temporal prefetches (`_MM_HINT_NTA`) a fixed distance ahead. The stores are normal cached stores and the
prefetch hint only limits cache pollution: data that fits in the cache can still be served from it (see the
L3 note in §8.2). Each kernel refuses blocks smaller than 4 KB.

**Repetitions** (`repeats()`): `max(1, Test Time(%) × global Time(%) / 2000)`. For example, Absolut
(`Time (%)=1670`): Test 1 (`240`) → 200 verify rounds; the mirror tests (`20`) → 16 rounds.

### 8.1 The base pattern (`base_pattern()`)

A 48-byte pattern derived from an address:

1. `p = address >> 12` (the 4 KB page number), folded: `p += p >> 16`. Take 16 bits `dx = p` and `ax = ~p`.
2. With `swap` set (SimpleTest), `dx` and `ax` trade places on even pages (bit 12 clear).
3. The buffer is filled one "DIMM word" at a time: a word of `dx` lanes, then a word of `ax` lanes, each
   16-bit lane rotated left by one bit from the previous lane. **Adjacent bus words are bitwise
   complements**, which maximizes switching on the data lines.
4. Word size = `DIMM width / 8` (8 bytes), doubled when `Channels > 1` and `Interleave Type = 0`.

The pattern depends on the (virtual) address, so a word that lands in the wrong place, or survives from a
previous cycle, doesn't match. Pages whose folded numbers are equal (65535 pages, about 256 MB, apart) share
the same pattern.

With `--alt-polarity`, RefreshStable writes the complement of this pattern on even cycles, so every cell is
also tested holding the other value (a cell that only leaks one way is caught). Off by default, as in TM5.

### 8.2 `SimpleTest` (destructive)

Write a pattern over the block, read it back `repeats` times, four times over with different seeds.

- **Chunk** = `word bytes × Operation Block / 8` = 64 bytes with the defaults: three 16-byte stores of the
  48-byte pattern plus one tail store.
- **Passes:** 4 → 1. Seed = block address + `pass << 12`, with `swap` on. The base pattern only uses address
  bits 12 and up, so each pass writes the pattern of a different page. (TM5 adds the plain pass number, which
  makes all four passes write the same data; memtest deliberately differs here.)
- **Pattern Mode** (applied before every chunk):
  - `0`: the base pattern, unchanged across the block.
  - `1`: XOR with fixed constants, and each 16-byte register is incremented by a constant after every store,
    so the pattern changes along the block.
  - `2`: pseudo-random mixing with 16-bit multiplies by `Param0`; the per-store increment is derived from
    `Param1`.
- **Parameter (stride):** `0` = sequential. Otherwise chunks are visited in an interleaved order:
  `gap = (Parameter × Channels − 1) × chunk` (× Channels only when interleaved), so the block is walked as
  `gap/chunk + 1` lanes, each lane stepping `chunk + gap` bytes. For example, `Parameter=256` with 2 channels
  → 512 lanes, 32 KB stride: every access jumps to a different DRAM row/bank region.
- **Verify:** the same walk regenerates the expected values and ORs `read XOR expected` into one 128-bit
  mask. At the end of a round, a non-zero mask is an error; the kernel stops at the first failing round.
  A compiler barrier before each round makes sure every round really re-reads memory.
- **Cache residency:** a round reads back a block that was just written. When the blocks of all threads that
  share the L3 fit in it (e.g. 4 MB blocks × 8 threads in a 36 MB L3), most reads hit the cache, not DRAM.
  memtest says so at start ("warning: SimpleTest blocks of test(s) … fit in the … MB L3"); more threads or
  bigger blocks avoid it. The kernels themselves stay as in TM5.

### 8.3 `RefreshStable` (background pattern, Test 0)

- **Fill:** each 4 KB page gets the base pattern of its own address (`swap` off): 85 × 48 bytes + 16 bytes = 4096.
- **Verify:** recompute and compare the same way, one OR-mask for the whole range.
- It has no repetitions of its own; its job is to hold data for a long time between checks, so it catches
  cells that lose charge (retention / refresh timing, `tREFI`, `tRFC`) and data corrupted by heavy traffic
  elsewhere.

### 8.4 `MirrorMove` (data-preserving)

Each repetition swaps 16-byte pieces between mirrored positions across the whole block. Because the two
pointers run past each other, every pair is swapped twice and the data ends up where it started.

| `Parameter` | Mirror layout |
| --- | --- |
| `2` | Two halves, each mirrored in 32-byte steps |
| `3` | Thirds, mirrored in 16-byte steps |
| `4` | Quarters, mirrored in 16-byte steps |
| other | Whole block, 64-byte groups with their four 16-byte parts reversed |

Many reads and writes per byte, to opposite ends of the block at once: heavy read/write turnaround and
bank/row switching. Correctness is checked afterwards by the background-pattern verify (§7).

### 8.5 `MirrorMove128` (data-preserving)

Swaps mirrored 128-byte lines (two 64-byte cache lines) from both ends of the block. `Parameter` sets an
interleave: `stride = (Parameter + 1) × 128` bytes (capped at a quarter of the block), walked as
`Parameter + 1` lanes, so consecutive accesses are spread out. Verified the same way as `MirrorMove`.

### 8.6 `BlockMove`

Not implemented. A config that enables it gets a warning and the test is disabled, so it can't report
false errors on healthy RAM.

## 9. Error detection and reporting

- Each check produces a 128-bit OR-mask of `read XOR expected`. **A set bit means that bit position (within
  a 16-byte lane) flipped somewhere in the block.** The mask tells which data bits fail (a single bit lane
  usually points at one DQ line or chip).
- **Location:** on a failing check (error path only, the hot loop is unchanged) the block is read again to find
  the first bad 16-byte lane and how many lanes are bad. If the re-read is clean, the report says
  `not repeatable`: the read went wrong, not the stored data.
- An error report (`report()`) contains: time since start, test number, cycle, thread, offset of the block
  in that thread's memory (MB), and the mask, e.g.
  `*** ERROR 0:12:41  test 6, cycle 2, thread 17, +384 MB, xor mask 00000000000000000000000000000400, first at
  +0x18003a40, 1 bad lane(s)`.
- One report per failing check (per block, per step), not per bad bit.
- Counters: per test, for the whole run. Plain mode prints the first 100 reports; the terminal UI keeps the
  last 8.
- Which test gets the error is meaningful (§7): Test 0 = data changed while idle; a SimpleTest number =
  failed under that pattern/stride; a Mirror number = data lost while being moved.
- **ECC:** when the kernel's EDAC driver is loaded, the summary says how many errors the memory controller
  corrected (or caught uncorrectable) during the run: those never reach the test but mean the memory isn't stable.

## 10. Stopping, signals, exit codes

| Event | Effect |
| --- | --- |
| First `Ctrl+C` (`SIGINT`) | Sets the stop flag: threads finish the current block, skip the rest, print the summary |
| Second `Ctrl+C` | Restore THP settings and the screen, exit immediately: `1` if errors were found, else `130` |
| `SIGTERM`, `SIGHUP` | Same as a second `Ctrl+C` |
| Test memory can't be allocated | The run ends cleanly with `ABORTED` (exit `3`), or `FAILED` if earlier cycles found errors |
| Out of memory | `oom_score_adj=1000` makes memtest the kernel's first victim |

| Exit code | Meaning |
| --- | --- |
| `0` | Passed |
| `1` | Errors found |
| `2` | Bad usage or config: unknown option, a number out of range (`--cycles` 0–250, `--threads` 1–4096, `--mem` up to the available memory), `--pages` without `--linux` |
| `3` | `mmap` / thread / helper failure (`ABORTED`) |
| `130` | Stopped by the user |

## 11. Output protocol (for scripts and the GUI)

When stdout is not a terminal (or `TERM=dumb`), memtest prints plain lines that the GUI parses:

| Line | When |
| --- | --- |
| `memtest (MemTest: 4.0+1.0, … mode)  config: NAME` | Header |
| `sequence: 1 4 6 …`, `test  N: FUNCTION, block B, enabled` | Config summary |
| `memory lock: ok` / `missing` | Whether memory can be locked |
| `page sizes: 2 MB (no root, current), 1 MB (root), …` | Every size the kernel offers |
| `page sizes, one per cycle: …` | This run's rotation |
| `cycle C: T threads x W window(s) x M MB = X MB (P% of RAM)` | Start of each cycle |
| `pages: 2 MB (98% of memory)` | Page size actually obtained |
| `cycle C  step S/N  test X  sec s   total min   errors E` | A step finished on every thread |
| `*** ERROR …` | §9 |
| `threads s0 s1 …` / `stepdone d0 d1 …` / `errors e0 e1 …` | With `--progress`, every second: each thread's step (`-1` fill … `N` final verify, `-2` = allocating), how far it is into that step in per mille, and errors per test |
| `weights model w-1 w0 … wN` | With `--progress`, at the start: relative cost of each step (MB one thread sweeps) |
| `weights measured w-1 w0 … wN` | With `--progress`, after every complete cycle except the last: thread-seconds each step took |
| `PASSED` / `FAILED` / `STOPPED by user after M min: E error(s)` | Summary |

`--list` prints the header, config summary, memory-lock state and page sizes, then exits.

## 12. The GUI

`gui/main.cpp` (Qt6) contains no test logic; it is a front end for the `memtest` binary:

- On config change it runs `memtest <cfg> --list` and builds the test tiles, the page-size choices and the
  lock state from that output, so the GUI always agrees with the CLI's parser.
- **Start** runs `memtest <cfg> --cycles N --progress [--linux] [--pages …]` and turns each line (§11) into
  progress, per-test tiles, cycle results and log entries. Progress is work done, not steps passed (§12.1).
- **Stop** sends `SIGINT` (the clean stop of §10).
- **Root without running the GUI as root:** picking a page size that needs root starts
  `pkexec memtest --serve` once (`MEMTEST_ELEVATE` can replace `pkexec`, e.g. `sudo -n`). The helper reads
  commands on stdin: `run<TAB>args…` starts a test as root and relays its output, `stop` sends it `SIGINT`;
  it prints `serve ready` and `run exited <code>`. When the GUI closes its stdin (quit or crash), the helper
  sends `SIGTERM` to the running test (which restores THP settings) and exits.
- At startup, if memory locking is missing, it offers to run `setcap cap_ipc_lock+ep` on the binary.

### 12.1 Progress

Threads don't wait for each other between steps, the steps differ in cost by orders of magnitude (a 200-round
SimpleTest step vs a single fill), and one step on a whole window can last tens of seconds. So progress is
measured in work:

- **Within a step:** the kernels add the size of every full sweep (a write pass, a verify round, a mirror
  round, a RefreshStable check or fill) to the thread's counter, once per sweep, never in the inner loops.
  `step_cost()` predicts the same total from the block plan (`sched_test` checks that they match exactly for
  every step), so `stepdone` = swept ÷ predicted, smooth even inside a single whole-window block.
- **Step weights:** in cycle 1, the predicted bytes; from cycle 2, the measured durations of the previous cycle
  (reads of cache-resident blocks are much faster than DRAM traffic, so bytes alone misjudge those steps).
- **Overall bar:** Σ over steps of weight × the share of that step done, averaged over threads (every thread has
  the same memory, so this is the share of the cycle's work done), divided by the total weight. With N cycles:
  `(cycle − 1 + that) / N`; endless (`--cycles 0`): the current cycle, so it restarts at 0 each cycle.
- **Test tiles:** the same weighted share over the steps where that test is in the sequence; 100 % = all its
  runs this cycle finished on every thread. A test is *running* while any thread is on one of its steps or has
  passed one that others haven't reached yet. **Test 0** (RefreshStable) checks and refills the background around
  every block of every step, so its tile spans the whole cycle. Tiles reset at each new cycle.

## 13. Privileges: memory locking and root

- **Memory locking (`mlock`)** keeps the test memory in RAM. Without it the kernel may swap parts out, and
  those parts would be tested on disk instead of in RAM. It needs root, `CAP_IPC_LOCK`, or an unlimited
  `RLIMIT_MEMLOCK`. If it fails, memtest warns and uses `memset` to at least fault the pages in.
- The recommended fix is a file capability: `sudo setcap cap_ipc_lock+ep memtest` (`cmake --build build
  --target cap`, the AUR package, the CLI prompt and the GUI prompt all do this). It has to be redone after
  every rebuild, and does nothing on a `nosuid` mount. After applying it, the CLI re-execs itself
  (`MEMTEST_LOCK_ASKED` prevents a prompt loop).
- **Root** is only needed to switch THP sizes (§6). Everything else works as a normal user.

## 14. Self-test

`ctest` runs `tests/sched_test.c`, which includes `memtest.c` directly (with `MEMTEST_NO_MAIN`) and asserts:

- Absolut config parsing (31 sequence entries).
- Classic-mode sizing (`mt_threads`, `mt_mb_per_thread`), including the no-swap and floor cases.
- `block_bytes` for window fractions, MB sizes, wrap-around values and windows smaller than one granule.
- Error attribution on a 64 MB buffer: an injected bit flip before a SimpleTest step is booked on Test 0;
  one before a MirrorMove128 step is booked on that test; data-preserving tests add no false errors.
- A config with `BlockMove` disables it and reports no errors.
- Linux mode tests the window remainder.
- `kernel_test`: SimpleTest's last pass writes the next page's pattern (the four passes differ), `--alt-polarity`
  writes the complement, and the error path finds the first bad lane and counts the bad lanes.
- Every shipped config loads (`--linux --list`), bad options are refused, and `memtest-gui --selftest` runs a real
  64 MB, 3-cycle test offscreen.

## 15. Known limits

- **Virtual offsets.** Reports give the offset of the first bad lane in the thread's memory and the flipped bit
  lanes; patterns use virtual addresses, so there is no physical-address or DIMM mapping.
- **Window remainder, classic mode** (BUGS.md BUG-06): when a block size doesn't divide the window, the remainder
  is skipped by that test (e.g. `window/3` on 896 MB leaves 32 MB), as in TM5. It is still covered by the
  background fill and verify. Linux mode tests it.
- **`BlockMove`** is not implemented (§8.6).
- **x86-64 with SSE2 only.**
- **THP settings** are not restored after `SIGKILL` or a crash of the kernel itself; check
  `/sys/kernel/mm/transparent_hugepage/` if a run was killed hard.
- Linux mode leaves 1 GB of available memory untested on purpose, so the system stays usable.
