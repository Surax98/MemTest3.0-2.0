# 🧠 MemTest: 3.0+2.0

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/banner.png">
    <source media="(prefers-color-scheme: light)" srcset="docs/images/banner-light.png">
    <img alt="MemTest: 3.0+2.0" src="docs/images/banner.png">
  </picture>
</p>

> *"You Can (Not) Be Stable."*
>
> Named in the spirit of a certain robot-and-angst film series that could never settle on a version number.
> Your RAM overclock can't settle on stable either, so get in the tester, Shinji. 🤖💥

A multi-threaded **RAM stability tester for Linux**, with a terminal UI and a modern Qt6 GUI.

## ✨ Features

- 🔁 Config-driven test sequences (`configs/*.cfg`), run for N cycles or endlessly
- 🐧 **Linux optimized** mode: one thread per CPU, all free memory, locked
- 📐 Page size rotates every cycle: 2 MB ↔ 4 KB, and as root every mTHP size too
  (2 MB → 4 KB → 1 MB → … → 16 KB; THP settings are switched per cycle and restored at exit)
- 🏛️ **Classic** mode: thread count and memory sizing of 32-bit worker processes, 4 KB pages
- 🖥️ Live terminal view, or a Qt6 GUI with per-test progress, errors and log
- 🚨 Every error reports the test, cycle, thread, offset and flipped bits

📖 **How it works:** the algorithm, test kernels, memory sizing, page-size rotation, error reports and
output protocol are explained step by step in [HOW_IT_WORKS.md](HOW_IT_WORKS.md).

## 📦 Requirements

- `cmake` ≥ 3.16 and `gcc` (x86-64 with SSE2)
- Qt6 `base` + `svg` for the GUI (optional, skipped if missing)

## 📥 Install (Arch Linux)

```sh
yay -S memtest3.0+2.0     # or any AUR helper; the PKGBUILD lives in aur/
```

The package installs `memtest`, `memtest-gui` (with a desktop entry) and the configs, and allows
`memtest` to lock memory without root.

## ⬇️ Download (any Linux x86-64)

Grab `memtest-<version>-linux-x86_64.tar.gz` from the **Releases** page, unpack it, and run `./memtest-gui`.
It needs glibc ≥ 2.39 and Qt6 ≥ 6.4 (`qt6-base` + `qt6-svg`) installed.

📌 memtest locks its test memory in RAM so none of it gets swapped out untested. If it can't, both
`memtest` and the GUI offer the fix at startup (`setcap cap_ipc_lock+ep`, asks for your password once).

## 🔨 Build

```sh
cmake -S . -B build
cmake --build build -j
cmake --build build --target cap   # optional: memory-lock fix (memtest and the GUI also offer it)
```

## 🚀 Usage

**GUI**

```sh
./build/memtest-gui
```

Pick a config, a mode and the number of cycles, then press **Start test**. 🟢

**Pages** sets the page size of the test memory (preset to what your kernel uses now). Tick
**Rotate page sizes** to test several, one per cycle. 🟢 = works without root, 🔒 = needs root.
Picking a 🔒 size asks for your password once (via `pkexec`); after that every size is 🟢 and
tests run as root until you close the app. Root is needed because mTHP sizes can only be picked
by switching the system's THP settings, which memtest restores at exit.

**Terminal**

```sh
./build/memtest "configs/Absolut @ anta777.cfg" --linux --cycles 3
```

| Option | Meaning |
| --- | --- |
| `--linux` | Linux optimized mode (default: classic) |
| `--cycles N` | number of cycles, `0` = endless (max 250) |
| `--threads N` | override the thread count (1–4096) |
| `--mem MB` | test this much memory instead of the free memory (rounded up per thread, at most the available memory) |
| `--pages 2m,4k,…` | page sizes to use, one per cycle (default: 2 MB ↔ 4 KB, every size as root); `--linux` only |
| `--alt-polarity` | RefreshStable writes the inverted pattern on even cycles, so every cell is tested holding both values |
| `--list` | print the config's tests and the available page sizes, then exit |

To cover every page size the kernel offers (`--list` shows them; 9 on a recent x86 kernel), run as root with at least that many cycles:
`sudo ./build/memtest "configs/Absolut @ anta777.cfg" --linux --cycles 9`

Press `Ctrl+C` once to stop after the current block, twice to quit at once.
Exit code `0` = passed ✅, `1` = errors found ❌, `2` = bad usage or config, `3` = aborted (memory couldn't be
allocated), `130` = stopped.

## 🧪 Tests

```sh
cd build && ctest --output-on-failure
```

## 📁 Layout

```
src/       memtest CLI and test kernels (C)
gui/       Qt6 GUI (main.cpp) and resources: theme.qss, icons, fonts
configs/   test configurations
tests/     self-tests
HOW_IT_WORKS.md   in-depth guide to the internals
BUGS.md           bug audit ledger
```

## 📜 Credits

Configs by their authors (named in each file). Fonts: Inter and JetBrains Mono, SIL Open Font License.
