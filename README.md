# 🧠 MemTest1.0+4.0

> *"You Can (Not) Be Stable."*
>
> Named in the spirit of a certain robot-and-angst film series that could never settle on a version number.
> Your RAM overclock can't settle on stable either, so get in the tester, Shinji. 🤖💥

A multi-threaded **RAM stability tester for Linux**, with a terminal UI and a modern Qt6 GUI.

## ✨ Features

- 🔁 Config-driven test sequences (`configs/*.cfg`), run for N cycles or endlessly
- 🐧 **Linux optimized** mode: one thread per CPU, all free memory, locked, on 2 MB pages
- 🏛️ **Classic** mode: thread count and memory sizing of 32-bit worker processes
- 🖥️ Live terminal view, or a Qt6 GUI with per-test progress, errors and log
- 🚨 Every error reports the test, cycle, thread, offset and flipped bits

## 📦 Requirements

- `cmake` ≥ 3.16 and `gcc` (x86-64 with SSE2)
- Qt6 `base` + `svg` for the GUI (optional, skipped if missing)

## 📥 Install (Arch Linux)

```sh
yay -S memtest1.0+4.0     # or any AUR helper; the PKGBUILD lives in aur/
```

The package installs `memtest`, `memtest-gui` (with a desktop entry) and the configs, and allows
`memtest` to lock memory without root.

## ⬇️ Download (any Linux x86-64)

Grab `memtest-<version>-linux-x86_64.tar.gz` from the **Releases** page, unpack it, and run `./memtest-gui`.
It needs glibc ≥ 2.39 and Qt6 ≥ 6.4 (`qt6-base` + `qt6-svg`) installed. Once per download:

```sh
sudo setcap cap_ipc_lock+ep memtest   # lets memtest lock memory without root
```

## 🔨 Build

```sh
cmake -S . -B build
cmake --build build -j
cmake --build build --target cap   # once per rebuild: lets memtest lock memory without root
```

## 🚀 Usage

**GUI**

```sh
./build/memtest-gui
```

Pick a config, a mode and the number of cycles, then press **Start test**. 🟢

**Terminal**

```sh
./build/memtest "configs/Absolut @ anta777.cfg" --linux --cycles 3
```

| Option | Meaning |
| --- | --- |
| `--linux` | Linux optimized mode (default: classic) |
| `--cycles N` | number of cycles, `0` = endless |
| `--threads N` | override the thread count |
| `--mem MB` | test this much memory instead of the free memory (rounded up per thread) |
| `--list` | print the config's tests and exit |

Press `Ctrl+C` once to stop after the current block, twice to quit at once.
Exit code `0` = passed ✅, `1` = errors found ❌, `130` = stopped.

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
```

## 📜 Credits

Configs by their authors (named in each file). Fonts: Inter and JetBrains Mono, SIL Open Font License.
