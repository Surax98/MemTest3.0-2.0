# Bug ledger

Audit of 2026-12-09 (branch `fix/audit-bugs`). Severity: critical / high / medium / low.
Status: open / fixed / fixed, unverified / needs decision / won't fix / not a bug.

| ID | Sev | Where | Status |
| --- | --- | --- | --- |
| BUG-01 | high | `src/memtest.c` main, oom_score_adj | fixed |
| BUG-02 | medium | `src/memtest.c` load_cfg / kernel, BlockMove | fixed |
| BUG-03 | medium | `src/memtest.c` pages_init | fixed, unverified |
| BUG-04 | medium | `gui/main.cpp` refresh, test tiles | fixed |
| BUG-05 | low | `src/memtest.c` UI-shared globals | fixed |
| BUG-08 | low | `gui/main.cpp` setState, error card colours | fixed |
| BUG-06 | low | `src/memtest.c` run_step, window tail | fixed in Linux mode (classic kept as TM5) |
| BUG-09 | medium | `src/kernels.c` mt_simple, pass seed | fixed (deliberate TM5 difference) |
| BUG-10 | medium | `src/memtest.c` main, option parsing | fixed |
| BUG-11 | medium | `src/memtest.c` worker, mmap failure | fixed |
| BUG-12 | low | `src/memtest.c` on_sigint2, exit code | fixed |
| BUG-07 | low | `src/memtest.c` pages_init / thp_restore | fixed |
| NB-01 | - | clang-tidy: mmap size 0, `tid` leak, taint on execv | not a bug |

## BUG-01 (high): OOM protection is off whenever memtest can lock memory without root
- **Where:** `src/memtest.c`, main, the `/proc/self/oom_score_adj` write.
- **What:** memtest sets `oom_score_adj=1000` so that, when memory runs out, the kernel kills the test and not
  the user's apps. The recommended setup (`setcap cap_ipc_lock+ep`, applied by the `cap` target, the AUR
  `post_install`, the CLI prompt and the GUI prompt) gives the binary a file capability. Such a process is
  non-dumpable, so its `/proc/self/*` files are owned by root and the write fails silently.
- **Trigger:** `build/memtest` with `cap_ipc_lock=ep`, run `--linux --cycles 0 --mem 64`, read
  `/proc/<pid>/oom_score_adj`: **200** (inherited, file owner root). The same binary without the capability: **1000**.
- **Fix:** `prctl(PR_SET_DUMPABLE, 1)` right before the write. ptrace still needs the tracer to hold our capabilities.
- **Evidence:** after the fix, with the capability (CapEff 0x4000): `oom_score_adj=1000`, owner `surax`. ctest passes.

## BUG-02 (medium): a config with BlockMove reports memory errors on healthy RAM
- **Where:** `src/memtest.c` `kernel()` (default branch returns 0) and `run_step()` (0 = report an error).
- **What:** BlockMove is not implemented. Every block of such a test was booked as an error with an all-zero
  xor mask, so the run ended `FAILED` (exit 1) although nothing was wrong. Only a warning hinted at it.
- **Trigger:** a config with `[Test1] Function=BlockMove` in the sequence, any machine: errors on test 1 every block.
- **Fix:** load_cfg turns BlockMove tests off (`enable = 0`) with a warning: "not implemented, skipped".
- **Evidence:** new check in `tests/sched_test.c` (temp config with a BlockMove test: it is disabled and
  `run_step` books no error). It failed before the fix (assert on `enable == 0`), passes after.

## BUG-03 (medium): Linux mode never tests 2 MB pages on kernels older than 6.8
- **Where:** `src/memtest.c` `pages_init()`.
- **What:** the usable page size was found only from the per-size files `hugepages-<N>kB/enabled`. Those exist
  since kernel 6.8 (mTHP). On older kernels (Debian 12: 6.1, Ubuntu 22.04: 5.15, RHEL 9: 5.14) `nthp` stays 0, so
  the cycle list is `{4 KB}` only, although the README promises 2 MB / 4 KB and THP may be on. `--pages 2m`
  is refused too, and the GUI lists only 4 KB. The sizes were also a fixed table (2 MB..16 KB), not what the
  kernel offers.
- **Trigger:** execution path: no `hugepages-*` dirs -> `usable = 0` -> `page_kb = {4}`.
- **Fix:** the list is now read from the kernel, not a fixed table: every `hugepages-<N>kB` folder with an
  `enabled` switch, largest first (8 kB exists on this kernel for shmem only and is skipped). With no per-size
  switches, the top-level `transparent_hugepage/enabled` drives the PMD size read from `hpage_pmd_size` (not an
  assumed 2 MB). The 2 MB special cases (AnonHugePages, nr_anon) use that PMD size too.
- **Evidence:** a copy built with `THP` pointing at fake sysfs folders, `--linux --list`:
  - pre-6.8 x86 (only `enabled` + `hpage_pmd_size`): before `4 KB` only, after `2 MB (no root, current), 4 KB`;
  - pre-6.8 with a 512 MB PMD: `512 MB, 4 KB`; no THP at all: `4 KB`;
  - mTHP kernel with 2048/64/16 kB switches and a shmem-only 8 kB folder: `2 MB, 64 KB, 16 KB, 4 KB`;
  - as root on that layout: cycles 2 MB, 4 KB, 64 KB, 16 KB, settings restored at exit.
  Real 7.3 kernel: same 9 sizes as before; ctest and GUI selftest pass. **Unverified** on a real pre-6.8 kernel:
  run `memtest <cfg> --linux --list` there and check that `page sizes:` shows `2 MB`.

## BUG-04 (medium): after a run, tiles show "Passed" for a test that failed in an earlier cycle
- **Where:** `gui/main.cpp` `refresh()`, `err = errNow[t] - errAtCycle[t]`.
- **What:** tile errors are counted per cycle (fine while running: "this cycle"). After the run the tiles still
  show only the last cycle, so a test with errors in cycle 1 of 3 shows a green "Passed" next to "Test failed".
- **Trigger:** errors only in cycle 1 of 3 -> `errAtCycle[t] == errNow[t]` from cycle 2 on -> `err = 0` -> "Passed".
- **Fix:** once the run is over, tiles use the whole-run count `errNow[t]`.
- **Evidence:** a fake `memtest` next to a copy of the GUI replays real output with one error on test 1 in cycle 1
  (offscreen selftest run). Before: run FAILED, tiles "6 passed". After: "5 passed", tile 01 "Failed · 1 err"
  (screenshot checked). Real GUI selftest (3-cycle run) still passes.

## BUG-05 (low): data races on values shared with the UI thread (ThreadSanitizer)
- **Where:** `src/memtest.c` `ui_quit` (volatile int, main vs ui_loop), `cur_cycle` / `prev_cycle` / `t_cycle` /
  `t_start` (worker vs draw / report).
- **What:** plain (non-atomic) shared variables: undefined behaviour in C11. In practice only a stale number on screen.
- **Trigger:** `-fsanitize=thread` build, `--linux --cycles 3 --threads 4 --mem 64` in a terminal: 3 race reports;
  with `--progress`: 1 (ui_quit).
- **Fix:** make them `_Atomic` (no logic change).
- **Evidence:** same TSan runs after the fix: 0 reports. ctest passes.

## BUG-08 (low): the error card keeps its green "no errors" colours on a failed run
- **Where:** `gui/main.cpp` `setState()`; `gui/resources/theme.qss` `#errCard[bad="true"] QLabel#errCount` etc.
- **What:** Qt applies descendant rules that depend on a parent's dynamic property only when the child is
  re-polished. setState re-polished the card alone, so the count, "ERRORS" label and note stayed green on the red card.
- **Trigger:** any run with errors: the card turns red, the big error count stays green (seen in the BUG-04 screenshot).
- **Fix:** setState re-polishes the widget's children too.
- **Evidence:** same fake failing run: count, label and note now red (screenshot checked). Real GUI selftest passes.

## BUG-06 (low, fixed in Linux mode): part of each window is skipped by tests whose blocks don't divide it
- **Where:** `src/memtest.c` `run_step()`: `while (rem >= blk)` drops the remainder.
- **What:** `Test Block Size=2` gives window/3 rounded down to 16 MB. On this machine (896 MB windows) that is
  288 MB x 3 = 864 MB, so 32 MB (3.6%) of every window never sees that test. Linux-mode windows can also be any
  multiple of 16 MB, so fixed 32/64 MB blocks can leave 16-48 MB.
- **Options:** (a) keep: same as the original program (sched_test pins `window/3/16*16`); (b) the last block
  takes the remainder (`if (rem < 2 * blk) blk = rem;`, one line, changes the block size of the last block);
  (c) round Linux-mode windows to a multiple of 64 MB (fixes fixed sizes, not window/3).
- **Decision:** (b) in Linux mode only; classic mode stays identical to TM5.
- **Evidence:** `sched_test` (24 MB blocks on a 64 MB window: a flip in the last 16 MB is caught).

## BUG-09 (medium): SimpleTest's four passes wrote the same data
- **Where:** `src/kernels.c` `mt_simple()`: `seed = base + pass`.
- **What:** `base_pattern()` only uses address bits 12 and up, so adding 1..4 changed nothing: the four passes were
  four identical write/verify sweeps. (The original program does the same.)
- **Fix:** `seed = base + (pass << 12)`: each pass writes a different page's pattern.
- **Evidence:** `kernel_test` (after the run the block holds the next page's pattern, not its own).

## BUG-10 (medium): numeric options were parsed with atoi
- **Where:** `src/memtest.c` main.
- **What:** `--cycles abc` became 0 = endless; `--mem 16G` became 16 MB; `--threads 0` or negatives were accepted;
  `--pages` was silently ignored in classic mode.
- **Fix:** whole decimal numbers in range (`--cycles` 0–250, `--threads` 1–4096, `--mem` up to MemAvailable), and
  `--pages` needs `--linux`; otherwise exit 2. The GUI only passes `--pages` in Linux mode.
- **Evidence:** ctest `cli_bad_cycles`, `cli_pages_needs_linux`.

## BUG-11 (medium): a failed test-memory mmap killed the run with exit(3)
- **Where:** `src/memtest.c` worker.
- **What:** `exit(3)` from a worker thread skipped the summary (errors of earlier cycles were lost) and raced
  the other threads' atexit handlers. The GUI showed it as "Test failed".
- **Fix:** the failing thread sets the stop flag and keeps the barriers balanced; the summary says `ABORTED` (exit 3)
  or `FAILED` if errors were found. The GUI shows "Test aborted" with the exit code.
- **Evidence:** not exercised by a test (needs an allocation failure).

## BUG-12 (low): a second Ctrl+C or SIGTERM exited 130 even after errors
- **Where:** `src/memtest.c` `on_sigint2()`.
- **Fix:** exit 1 when any error was counted, so scripts never read an interrupted failing run as "stopped".

## BUG-07 (low): two root runs at once can leave the THP settings changed
- **Where:** `src/memtest.c` `pages_init()` saves sysfs values, `thp_restore()` writes them back.
- **What:** a second root instance started while the first one has switched THP saved the switched values
  ("never" / "madvise") as the originals, and put those back at exit, after the first one restored the real ones.
- **Trigger:** `sudo memtest cfg --linux` twice (or GUI helper + CLI) with overlapping mTHP cycles.
- **Fix:** a root run takes `flock` on `/run/memtest-thp.lock` *before* reading the settings and keeps it until exit
  (the kernel drops it even after SIGKILL). A second root run that can't get it doesn't switch THP: it warns and
  uses only the sizes available right now; `--pages` with a size it would have to switch is refused with a message.
- **Evidence:** copy of memtest on a fake sysfs folder (writes replace the file, like sysfs), two root runs: A
  switches to 1 MB, B starts, A stops, then B stops. Before: left `2048=[never] 1024=[madvise]` (originals
  `[inherit] [never]`). After: originals back, B printed the warning. A single root run still switches and restores.

## NB-01: static analysis hits that are not bugs
- clang-analyzer "mmap size 0" (line ~513): `wmb >= gran > 0` on every path (`mb >= gran`, `nw <= mb/gran`).
- clang-analyzer "leak of `tid`": freed by process exit.
- clang-analyzer taint on `execv(self, argv)`: restarts the same binary with the user's own arguments, on purpose.
- gcc `-fanalyzer`: no warnings. clang-tidy bugprone: only style (signed bitwise, `strcmp` without `== 0`).
