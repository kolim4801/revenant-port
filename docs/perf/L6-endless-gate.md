# L6 Endless gate

## Scope and verification summary

- Step A5.2 Host Release passed `47/47` CTest tests in `19.94 s` with 0 warnings.
- Host ASan+UBSan passed `47/47` CTest tests in `31.97 s` with 0 warnings and 0 leaks.
- Both host runs used `RVN_OWNER_DIR=<path-to-installed-revenant>`.
- ARM64 musl/QEMU passed `47/47` CTest tests in `20.20 s` using `sh tools/ci-arm64.sh`.
- The previous gate recorded `clean` from `./tools/check-clean.sh .` and zero network stack added (D-004).
- The clean-room `Modules/Endless.rvm` CLI build and validation recorded the same pool hash and manifest digest.

```text
EDITOR_ENDLESS_BUILD ... pool_hash=24bd11d03330ed69 manifest_digest=9cb08198fe19eae7 OK
EDITOR_ENDLESS_VALIDATE pool_hash=24bd11d03330ed69 manifest_digest=9cb08198fe19eae7 OK
```

- The live runtime smoke command `revenantport --data ... --spawn Town --endless --endless-module .../Endless.rvm --coop 4 --ticks 15` returned `RESULT ticks=15 rate=30 present=sw frames=15 cmds=0`.

## Cross-architecture digest parity

x86_64 Release and ARM64 musl/QEMU produced a bit-identical Step A5.2 runtime digest.

```text
RUNTIME_LIVE_DIGEST rvm=9cb08198fe19eae7 vanilla=ae84b0195341bd1d endless=c8f789ca29f135e3
```

The previous gate recorded these bit-identical Endless digests.

```text
ENDLESS_CORE_DIGEST zero_drift=2dac5ed32fa48441 item=46a067edf45338b8 mods=77bd2e073511187d manifest=537d0f57c80dc6fb
ENDLESS_DUNGEON_DIGEST floor=d7c0e80fff41db1d uber=611c7dda7f25e311 pool=24bd11d03330ed69
ENDLESS_ENDGAME_DIGEST xp=ac12bf8d174df0eb players=6a1b3640ea2180bc ranked=3a3ca9114f404bfe pack=9310c5f7a2e30b45
```

## Stripped binaries and budgets

Binary size limits are from [MASTER-PLAN §7](../plan/MASTER-PLAN.md#7-vim1s-budgets--acceptance-criteria).

| Build | Binary | Stripped bytes | §7 size limit (B) |
|---|---|---:|---:|
| ARM64 musl static | `revenantport.stripped` | 2,424,432 | 12,582,912 |
| ARM64 musl static | `revenant-editor.stripped` | 2,084,464 | 16,777,216 |

x86_64 Release ran with `RVN_ENFORCE_NATIVE_TIMING=1`. Its `area0` workload had `sectors=366`, `entities=20546`, and `cache_bytes=1907676`. Its `area1` workload had `sectors=122`, `entities=1522`, and `cache_bytes=1505436`.

ARM64 musl/QEMU serves as a functional and memory proxy. Its timing and memory rows retain the previously observed `PERF_REPORT` results. A dash indicates an unreported metric.

| Build | Workload | `sim_p95_us` | `sim_p99_us` | `frame_p95_us` | `frame_p99_us` | `rss_kib` | `hwm_kib` |
|---|---|---:|---:|---:|---:|---:|---:|
| x86_64 Release | `synthetic` | 3 | — | 1831 | — | 7036 | 7036 |
| x86_64 Release | `area0` | 5 | 5 | 15389 | 19675 | 25824 | 25824 |
| x86_64 Release | `area1` | 3 | 4 | 5986 | 10550 | 19844 | 25548 |
| ARM64 musl/QEMU | `synthetic` | 130 | — | 7885 | — | 11868 | 11868 |

| Build | Workload | `floor_gen_us` | `sim_p95_us` | `sim_p99_us` | `rss_kib` | `hwm_kib` |
|---|---|---:|---:|---:|---:|---:|
| x86_64 Release | `endless` | 194 | 4 | 10 | 6220 | 6976 |
| ARM64 musl/QEMU | `endless` | 4840 | 28 | 32 | 11836 | 11836 |
| Endless budget | | < 500,000 target / ≤ 5,000,000 ceiling | ≤ 8,000 | ≤ 12,000 | ≤ 196,608 | ≤ 393,216 |

## Feature and milestone coverage

The software gates are complete. The table maps the [Endless feature inventory](../plan/MASTER-PLAN.md) and [L6 roadmap](../../ROADMAP.md) to related gates.

| Milestone | Feature | Coverage area | Software gates |
|---|---|---|---|
| L6-01 | Cross-cutting | Opt-in ruleset, isolated persistence, vanilla zero drift | `endless_core_gate` |
| L6-02 | F-045 | Seeded loot, affixes, and rarity cues | `endless_core_gate` |
| L6-03 | F-045 | Sockets, Talisman-Words, Transmutation Altar, and Account Shared Stash | `endless_core_gate`, `screen_gate` |
| L6-04 | F-044 | Ascension tiers, elite packs, seed rerolls, and Surges | `endless_core_gate` |
| L6-05 | F-046 | Sector templates, connectors, and room validation | `endless_dungeon_gate` |
| L6-06 | F-046 | Deterministic floor stitching, Waystones, and Floor Guardians | `endless_dungeon_gate` |
| L6-07 | F-046 | Three-key Uber Circuit and rewards | `endless_dungeon_gate` |
| L6-08 | F-047 | Level 30–99 XP, Mastery Trees, and respec | `endless_endgame_gate` |
| L6-09 | F-048 | Player scaling, Hardcore, and offline seeded challenges | `endless_endgame_gate` |
| L6-10 | F-048 | Controller navigation, menu-only touch, and shared-screen leash | `screen_gate`, `endless_dungeon_gate` |
| L6-11 | F-044–F-048 | Editor pools, digest parity, and performance budgets | `endless_core_gate`, `endless_dungeon_gate`, `endless_endgame_gate`, `perf_budget_gate` |
| L6-11 | F-044–F-048 | Live vanilla and Endless runtime (`src/app_runtime.{h,c}`, `src/main.c`) and `revenant-editor --build-endless-rvm` | `runtime_live_gate` |
| L6-01–L6-11 | Cross-cutting | Clean-room and C11 repository checks | `check_clean`, `no_cxx` |

## Hardware blockers

Physical VIM1S `OWN-5` remains pending (`vim1s [OFFLINE]`), including live Mali GLES2 verification and on-board timing for `L5-10b` and `L6-11`.
