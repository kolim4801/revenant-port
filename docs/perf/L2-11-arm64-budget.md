# L2-11 ARM64 budget measurements

Baseline commit `d3ff7dd`. The table below applies the relevant [MASTER-PLAN §7 targets](../plan/MASTER-PLAN.md#7-vim1s-budgets--acceptance-criteria) to the measured `perf_budget_gate` workloads at 640×480.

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

## Khadas VIM1S sign-off

The QEMU run serves only as a functional and process-memory proxy. Its 2 GiB cgroup limit is a run setting, separate from the §7 512 MiB cgroup memory target. The `sdl2-musl` cross build is headless. `OPEN-015` remains open for the GLES2 path and live KMSDRM/Mali-G31 timing sign-off on the Khadas VIM1S. [VIM1S build and measurement notes](../VIM1S.md)
