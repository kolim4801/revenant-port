# Khadas VIM1S runbook (L0-7)

The **Khadas VIM1S** is the minimum hardware bar (MASTER-PLAN §7 budgets). This is
the build / test / deploy runbook for the board; it was validated end-to-end on
2026-11-17 with the L0 asset-free skeleton. Docs only — no game data here (AGENTS.md
rule 1); assets arrive with L1/OWN.

## Target profile

| property | value |
|---|---|
| SoC | Amlogic S905Y4 |
| CPU | 4× ARM Cortex-A35, aarch64 (little-endian) |
| GPU | Mali-G31 MP2 Panfrost; GLES2 validated on the live board |
| RAM | 2 GB-class |
| display | KMSDRM (no X/Wayland), validated with SDL2 2.32.4; set `SDL_VIDEODRIVER=KMSDRM` or leave unset for auto-detection |
| L0 binary | **fully static aarch64/musl** — no loader/libc/SDL2 deps on the board |

## Board access (from aio-rs)

The board dials out via reverse SSH (no shared WLAN needed); full reference:
`organizer/DEVICE-SSH-ACCESS.md`.

```sh
ssh vim1s 'uname -m && nproc'      # aarch64, 4
board-cp push build-arm64-musl/revenantport.stripped /opt/revenantport/revenantport-l0
board-cp push tests/fixtures/settings.ini /opt/revenantport/revenant-settings.ini
```

## Cross root and provenance (`$RVN_VIM1S_CROSS_ROOT`, default `/opt/vim1s-cross`)

The toolchain and SDL2 live **outside** the repo (scratch-free, stable path); nothing
of it is ever committed (clean-room rule 1 — they are build tools, kept on disk).

| piece | provenance |
|---|---|
| `aarch64-linux-musl-cross/` | musl.cc GCC 11.2.1 (aarch64-linux-musl), static libc |
| `sdl2-musl/` | SDL2 **2.30.11**, installed static headless build (dummy video/audio kept, every host-driver disabled — no X11/Wayland/KMSDRM/ALSA deps), `lib/pkgconfig/sdl2.pc` prefix fixed to this copy |

SDL2 rebuild recipe (same profile, `--prefix` adjusted):

```sh
CC=<cross-root>/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc \
./configure --host=aarch64-linux-musl --prefix=<cross-root>/sdl2-musl \
  --disable-shared --enable-static --disable-sndio --disable-pipewire \
  --disable-video-opengles2 --disable-video-opengl --disable-video-vulkan \
  --disable-video-x11 --disable-video-wayland --disable-video-kmsdrm \
  --disable-video-offscreen --disable-video-vivante --disable-video-cocoa \
  --disable-video-metal --disable-oss --disable-alsa --disable-pulseaudio \
  --disable-jack --disable-esd --disable-arts --disable-dbus --disable-hidapi \
  --disable-libsamplerate --disable-ime --disable-ibus --disable-fcitx --disable-rpath
make -j && make install
```

The validated windowed board build uses dynamic glibc and SDL2 with KMSDRM + GLES2.
It links `libSDL2-2.0.so.0`, `libm.so.6`, and `libc.so.6`; use
`LD_LIBRARY_PATH=/usr/lib/aarch64-linux-gnu:/usr/lib` on the board.

## Build + cross-ctest (host, qemu-aarch64, VIM1S-class cgroup)

```sh
sh tools/ci-arm64.sh     # configure + build + ctest under the cgroup + smoke refs
```

One-shot does: `build-arm64-musl` (Release, `-static` musl, `-mcpu=cortex-a35`,
toolchain `cmake/toolchain-aarch64-musl.cmake`), strips a size-copy
(`revenantport.stripped`, **1 674 832 bytes** observed at L0-7 — a data point, not a
budget), then runs `ctest` inside the cgroup v2 sandbox `rvn-vim1s.slice`
(**cpu.max 400000/100000, memory.max 2 GiB** — the 4×A35/2 GB board class) and
prints the board-smoke reference lines. Host-tool tests (`no_cxx`, `check_clean`,
`perf_budgets_documented`) bypass `CMAKE_CROSSCOMPILING_EMULATOR`
(tests/CMakeLists.txt); everything else runs through `qemu-aarch64`.

**qemu caveat (family rule):** the capped run is a functional / portability /
RSS-class proxy only. Perf budgets (MASTER-PLAN §7) are **never** signed off from
qemu — device numbers come from the board, budget gates attach from L2 on.

## Board smoke (`--ticks` / `--replay` MATCH)

Determinism gate on real hardware: the L0-5 canonical little-endian folding must
make digests **arch-independent** — x86_64 host, qemu-aarch64 and the board all
fold identical lines (that exact identity is the L0-5 design contract, B-016
foundation). L0-7 measured (2026-11-17, host `build/`, qemu `build-arm64-musl/`,
board `/opt/revenantport/revenantport-l0`):

```console
$ /opt/revenantport/revenantport-l0 --replay 64 | grep '^REPLAY'
REPLAY ticks=64 seed=726576656e616e74 digest=8420e3e2f5574ec4 ctrl=b703cdf585b929ff MATCH
$ /opt/revenantport/revenantport-l0 --replay 1 | grep '^REPLAY'
REPLAY ticks=1 seed=726576656e616e74 digest=468a79806a6d944d ctrl=3512866f8e355d5c MATCH
$ /opt/revenantport/revenantport-l0 --ticks 60 --settings /opt/revenantport/revenant-settings.ini | grep '^RESULT'
RESULT ticks=60 rate=30 present=sw frames=60 cmds=0
$ /opt/revenantport/revenantport-l0 --ticks 3 | grep '^RESULT'
RESULT ticks=3 rate=30 present=sw frames=3 cmds=0
```

All four lines are byte-identical on x86_64, qemu-aarch64 and the board → **MATCH**.
Re-run this after every determinism-relevant change before merging (AGENTS.md rule 6);
any divergence is a blocking parity bug, not a board quirk.

## Live KMSDRM / Mali-G31 GLES2 verification (2026-12-25)

On the live VIM1S, Mali-G31 GLES2 with full effects reached 63.0–65.5 fps
(15.3–15.9 ms) in the 8-sprite / 6-light typical workload and 48.1–48.7 fps
(20.5–20.8 ms) in the 24-sprite / 16-light stress workload, up from
28.2–28.6 fps. `test_perf_budget` measured `synthetic` frame p95 at 3.35 ms
and sim p95 at 12 µs. `--replay 300` matched the host and QEMU results:
`digest=9fc775af78bd9ad9 ctrl=9d8f37fafcb4abad MATCH`. See the
[L2-11 ARM64 budget measurements](perf/L2-11-arm64-budget.md) for details.
