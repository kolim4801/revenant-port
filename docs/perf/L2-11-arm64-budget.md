# L2-11 ARM64 budget measurements

Historical L2-11 baseline commit `d3ff7dd`. The baseline tables below apply the relevant [MASTER-PLAN §7 targets](../plan/MASTER-PLAN.md#7-vim1s-budgets--acceptance-criteria) to the measured `perf_budget_gate` workloads at 640×480.

## Toolchains and run conditions

- **x86_64 Release** used `cc (Debian 14.2.0-19) 14.2.0` with `-O3 -DNDEBUG -std=c11 -Wall -Wextra -Wpedantic`. The run used `RVN_OWNER_DIR` and `RVN_ENFORCE_NATIVE_TIMING=1`.
- **ARM64 musl static cross** used `aarch64-linux-musl-gcc (GCC) 11.2.1 20211120` with `-mcpu=cortex-a35 -O3 -DNDEBUG -static -std=c11`. The run used `qemu-aarch64` inside cgroup v2 `rvn-vim1s.slice` with `cpu.max=400000 100000` and `memory.max=2147483648` (2 GiB).

## Gate measurements

`synthetic` covers 120 ticks with four-seat co-op, combat, software composition, and HUD. `area0` is level 0 with 366 sectors and 20,546 entities. `area1` is level 1 with 122 sectors and 1,522 entities. Dashes mark metrics absent from the sample.

| Build | Workload | cache_bytes | rss_kib | hwm_kib | sim_p95_us | sim_p99_us | frame_p95_us | frame_p99_us |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| x86_64 Release | synthetic | — | 6852 | 6852 | 3 | — | 897 | — |
| x86_64 Release | area0 | 1907676 | 25352 | 25352 | 4 | 14 | 10224 | 11692 |
| x86_64 Release | area1 | 1505436 | 19608 | 25256 | 3 | 3 | 5609 | 9557 |
| ARM64 musl / QEMU | synthetic | — | 11904 | 11904 | 97 | — | 3406 | — |
| ARM64 musl / QEMU | area0 | 1907676 | 29856 | 30304 | 22 | 92 | 57783 | 67603 |
| ARM64 musl / QEMU | area1 | 1505436 | 21600 | 30304 | 26 | 38 | 39000 | 42659 |

## Budget comparison

| Metric | §7 hard target | Maximum measured | Result for this measurement |
|---|---:|---:|---|
| Steady process RSS | ≤192 MiB | 29.2 MiB | PASS |
| Peak process HWM | ≤384 MiB | 29.6 MiB | PASS |
| Sprite cache | ≤64 MiB | 1.82 MiB (20 MiB configured cap) | PASS |
| Stripped engine binary | ≤12 MiB (12,582,912 B) | 1.86 MiB (1,949,264 B) | PASS |
| Native sim p95 | ≤8 ms | 4 µs | PASS on x86_64 |
| Native sim p99 | ≤12 ms | 14 µs | PASS on x86_64 |
| Native software compose p95 | ≤40 ms | 10.2 ms | PASS on x86_64 |
| Native software compose p99 | ≤66.7 ms | 11.692 ms | PASS on x86_64 |

The stripped size is for `build-arm64-musl/revenantport.stripped`, the static cross artifact. The native timing rows compare gate samples with the numerical thresholds. Full §7 acceptance also requires representative board workloads, presented-frame measurements, and the remaining system and editor budgets.

## Live Khadas VIM1S hardware & GLES2 verification (2026-12-25)

The live board uses an Amlogic S905Y4 (4× Cortex-A35), Mali-G31 MP2 Panfrost, Linux `vim1s-console 7.0.0+ #3 SMP PREEMPT aarch64`, Buildroot 2025.02.19, and SDL2 2.32.4 with KMSDRM + GLES2. The dynamic ARM64 glibc + SDL2 cross-build used `aarch64-linux-gnu-gcc -mcpu=cortex-a35 -O3 -DNDEBUG` against a VIM1S sysroot matching on-device `libSDL2-2.0.so.0.3200.4`, `libEGL.so.1`, `libGLESv2.so.2`, `libdrm.so.2`, and `libgbm.so.1`. The updated static musl stripped engine binary is 3,127,968 B (2.98 MiB), PASS against the §7 ≤12 MiB target.

Real VIM1S silicon `test_perf_budget`:

| Workload | floor_gen_us | sim_p95_us | sim_p99_us | frame_p95_us | rss_kib | hwm_kib |
|---|---:|---:|---:|---:|---:|---:|
| synthetic | — | 12 | — | 3345 | 6172 | 6172 |
| endless | 1354 | 34 | 42 | — | 5296 | 6000 |

The synthetic frame p95 is 3.345 ms, PASS against the §7 ≤40 ms target.

Updated x86_64 Release `test_perf_budget`, with `RVN_OWNER_DIR` and `RVN_ENFORCE_NATIVE_TIMING=1`:

| Workload | floor_gen_us | cache_bytes | rss_kib | hwm_kib | sim_p95_us | sim_p99_us | frame_p95_us | frame_p99_us |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| synthetic | — | — | 7008 | 7008 | 7 | — | 8628 | — |
| endless | 226 | — | 6252 | 6820 | 7 | 13 | — | — |
| area0 (366 sectors, 20,546 entities) | — | 3726228 | 31232 | 31232 | 6 | 6 | 16169 | 20590 |
| area1 (122 sectors, 1,522 entities) | — | 2225428 | 25312 | 30664 | 4 | 5 | 6003 | 9422 |

The live Mali-G31 MP2 KMSDRM/GLES2 benchmarks used a 640×480 viewport with 3D actors, rim, crevice AO, depth fog, quarter-res bloom, and HUD. All 60 frames in each GPU run reported `has_gpu_world=1`, with zero GL errors.

| Workload and path | Measured time | Rate |
|---|---|---|
| 24 sprites / 16 lights: Cortex-A35 CPU `rvn_scene_compose` | 75,808–82,647 µs | 12.1–13.2 fps |
| 24 sprites / 16 lights: Mali-G31 GLES2, single-threaded GPU-world baseline `18d37d8` | gbuf 18,676–19,963 µs; GPU present 15,530–16,259 µs; total 34,935–35,494 µs | 28.2–28.6 fps |
| 24 sprites / 16 lights: Mali-G31 GLES2, optimized | gbuf 6,217–6,218 µs; GPU present 14,300–14,590 µs; total 20,519–20,807 µs | 48.1–48.7 fps |
| 8 sprites / 6 lights: Mali-G31 GLES2, optimized | gbuf 2,728–2,840 µs; GPU present 12,548–13,024 µs; total 15,276–15,864 µs | 63.0–65.5 fps |

The optimized path uses a 4-core cache-tiled G-buffer, native RGBA ping-pong, mixed-precision FP16 `mediump`, and split actor/terrain light loops, with zero fidelity loss. In the stress case, G-buffer composition is 3.1× faster and frame rate is up 71% versus `18d37d8`. The typical workload meets 60 fps with full effects on VIM1S.

The live determinism gate was bit-identical across the x86_64 host, `qemu-aarch64`, and VIM1S silicon:

```text
REPLAY ticks=300 seed=726576656e616e74 digest=9fc775af78bd9ad9 ctrl=9d8f37fafcb4abad MATCH
```

## Khadas VIM1S sign-off

The QEMU run serves only as a functional and process-memory proxy. Its 2 GiB cgroup limit is a run setting, separate from the §7 512 MiB cgroup memory target. The `sdl2-musl` cross build is headless. `OPEN-015` KMSDRM/Mali-G31 GLES2 driver stack, GPU 3D lighting + bloom shaders, native board `synthetic`/`endless` budgets, and `--replay 300` determinism are verified on live Khadas VIM1S hardware. Full on-board retail `area0`/`area1` runs were deferred because the reverse-SSH tunnel throttled the 364 MB archive transfer to approximately 68 KB/s; x86_64 retail `area0`/`area1` runs remain verified. [VIM1S build and measurement notes](../VIM1S.md)
