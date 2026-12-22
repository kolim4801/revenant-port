# L5 release gate

## Scope and verification summary

- Host Release passed `43/43` CTest tests in `6.39 s` with 0 compiler warnings (`-std=c11 -Wall -Wextra -Wpedantic`).
- Host ASan+UBSan passed `43/43` CTest tests in `9.93 s` with 0 compiler warnings.
- ARM64 musl/QEMU passed `43/43` CTest tests in `13.64 s` using `tools/ci-arm64.sh` inside `rvn-vim1s.slice`.

```text
REPLAY ticks=64 seed=726576656e616e74 digest=8420e3e2f5574ec4 ctrl=b703cdf585b929ff MATCH
RESULT ticks=60 rate=30 present=sw frames=60 cmds=0
EDITOR_RESULT ticks=5 frames=5 doc_hash=81d23fd7003c2305
```

- With `RVN_OWNER_DIR=<path-to-installed-revenant>`, `test_editor` and `test_mp` passed under x86_64 Release, x86_64 ASan+UBSan, and ARM64 musl/QEMU. The `revenant-editor` `--new` / `--package` / `--open` / `--playtest` round-trip produced `sim_digest=ec0bcf2cbf366ad9` on both x86_64 and ARM64.
- `./tools/check-clean.sh .` reported `clean`. The `readelf -d` direct `NEEDED` entries show zero direct network libraries.

| Binary | Direct `NEEDED` entries |
|---|---|
| `./build/revenantport` | `libm.so.6`, `libSDL2-2.0.so.0`, `libc.so.6` |
| `./build/revenant-editor` | `libSDL2-2.0.so.0`, `libc.so.6` |

The host glibc package lists LGPL terms in `/usr/share/doc/libc6/copyright`. Both binaries directly list `libc.so.6`.

## Stripped binaries and budgets

Binary size limits are from [MASTER-PLAN §7](../plan/MASTER-PLAN.md#7-vim1s-budgets--acceptance-criteria).

| Build | Binary | Stripped bytes | §7 size limit (B) |
|---|---|---:|---:|
| x86_64 dynamic | `revenantport` | 429,000 | 12,582,912 |
| x86_64 dynamic | `revenant-editor` | 420,936 | 16,777,216 |
| ARM64 musl static | `revenantport.stripped` | 1,961,552 | 12,582,912 |
| ARM64 musl static | `revenant-editor.stripped` | 1,961,552 | 16,777,216 |

x86_64 Release `test_perf_budget` ran with `RVN_ENFORCE_NATIVE_TIMING=1`. Its `area0` workload had 366 sectors, 20,546 entities, and `cache_bytes=1907676`. Its `area1` workload had 122 sectors, 1,522 entities, and `cache_bytes=1505436`.

ARM64 musl/QEMU `test_perf_budget` serves as a functional and memory proxy. Physical board timing sign-off remains open. A dash indicates a metric absent from the recorded results.

| Build | Workload | `sim_p95_us` | `sim_p99_us` | `frame_p95_us` | `frame_p99_us` | `rss_kib` | `hwm_kib` |
|---|---|---:|---:|---:|---:|---:|---:|
| x86_64 Release | `synthetic` | 2 | — | 905 | — | 6864 | 6864 |
| x86_64 Release | `area0` | 3 | 9 | 8193 | 9718 | 25508 | 25508 |
| x86_64 Release | `area1` | 2 | 2 | 5047 | 8117 | 19760 | 25140 |
| ARM64 musl/QEMU | `synthetic` | 51 | — | 3157 | — | 11764 | 11764 |
| ARM64 musl/QEMU | `area0` | 21 | 80 | 47968 | 50563 | 31400 | 31524 |
| ARM64 musl/QEMU | `area1` | 25 | 76 | 24994 | 27654 | 23104 | 31524 |

## Vanilla parity coverage

The table maps all 43 [MASTER-PLAN inventory rows](../plan/MASTER-PLAN.md) to related C11 modules and registered CTest gates. The gates cover specific behaviors within each row. Feature-child and physical hardware acceptance criteria are tracked in the plan. Cross-cutting gates are `perf_budget_gate`, `check_clean`, and `no_cxx`.

| ID | Inventory area | C11 modules | CTest gates |
|---|---|---|---|
| F-001 | Campaign and branching | `src/sim/campaign.{h,c}`, `src/sim/script.{h,c}` | `campaign_gate`, `script_gate` |
| F-002 | World areas and transitions | `src/sim/world.{h,c}`, `src/sim/walkmap.{h,c}`, `src/sim/catalog.{h,c}`, `src/fmt/map.{h,c}` | `world_gate`, `walkmap_gate`, `catalog_gate`, `fmt_map_gate` |
| F-003 | Player behavior and progression | `src/sim/campaign.{h,c}`, `src/sim/combat.{h,c}`, `src/sim/item.{h,c}` | `campaign_gate`, `combat_gate`, `item_gate` |
| F-004 | NPCs, enemies, and encounters | `src/sim/catalog.{h,c}`, `src/sim/world.{h,c}`, `src/ai/ai.{h,c}` | `catalog_gate`, `world_gate`, `ai_gate` |
| F-005 | Dialogue, services, and quest conditions | `src/sim/campaign.{h,c}`, `src/sim/script.{h,c}`, `src/ui/screen.{h,c}` | `campaign_gate`, `script_gate`, `screen_gate` |
| F-006 | Movement, targeting, and interaction | `src/input/input.{h,c}`, `src/sim/world.{h,c}`, `src/sim/nav.{h,c}` | `input_gate`, `world_gate`, `nav_gate` |
| F-007 | Camera and projection | `src/render/render.{h,c}`, `src/sim/coop.{h,c}` | `present_parity_gate`, `coop_gate` |
| F-008 | Combat moves and timing | `src/sim/combat.{h,c}`, `src/sim/catalog.{h,c}` | `combat_gate`, `catalog_gate` |
| F-009 | Defense, collision, and targeting | `src/sim/combat.{h,c}`, `src/sim/walkmap.{h,c}`, `src/sim/nav.{h,c}` | `combat_gate`, `walkmap_gate`, `nav_gate` |
| F-010 | Weapons and ranged actions | `src/sim/combat.{h,c}`, `src/sim/item.{h,c}`, `src/sim/catalog.{h,c}` | `combat_gate`, `item_gate`, `catalog_gate` |
| F-011 | Spell construction and casting | `src/sim/spell.{h,c}`, `src/sim/catalog.{h,c}` | `spell_gate`, `catalog_gate` |
| F-012 | Attributes, skills, and training | `src/sim/campaign.{h,c}`, `src/sim/combat.{h,c}` | `campaign_gate`, `combat_gate` |
| F-013 | Resources and status effects | `src/sim/combat.{h,c}`, `src/sim/spell.{h,c}` | `combat_gate`, `spell_gate` |
| F-014 | Inventory, equipment, and appearance | `src/sim/item.{h,c}`, `src/render/sprite.{h,c}` | `item_gate`, `sprite_gate` |
| F-015 | Shops and currency | `src/sim/item.{h,c}`, `src/sim/campaign.{h,c}` | `item_gate`, `campaign_gate` |
| F-016 | Exploration interactions | `src/sim/world.{h,c}`, `src/sim/script.{h,c}`, `src/sim/campaign.{h,c}` | `world_gate`, `script_gate`, `campaign_gate` |
| F-017 | AI perception and navigation | `src/ai/ai.{h,c}`, `src/sim/nav.{h,c}` | `ai_gate`, `nav_gate` |
| F-018 | Death, respawn, and persistence | `src/sim/combat.{h,c}`, `src/sim/mp.{h,c}`, `src/sim/persist.{h,c}` | `combat_gate`, `mp_gate`, `persist_gate` |
| F-019 | Difficulty and gameplay options | `src/sim/campaign.{h,c}`, `src/ui/screen.{h,c}` | `campaign_gate`, `screen_gate` |
| F-020 | Scripts, events, and timers | `src/sim/script.{h,c}`, `src/sim/campaign.{h,c}` | `script_gate`, `campaign_gate` |
| F-021 | Startup and menu flow | `src/ui/screen.{h,c}`, `src/ui/ui.{h,c}` | `screen_gate`, `ui_gate` |
| F-022 | Save menus and pause flow | `src/ui/screen.{h,c}`, `src/sim/persist.{h,c}` | `screen_gate`, `persist_gate` |
| F-023 | HUD, inventory, spells, and map UI | `src/ui/ui.{h,c}`, `src/ui/screen.{h,c}` | `ui_gate`, `screen_gate` |
| F-024 | Dialogue, trade, and training UI | `src/ui/ui.{h,c}`, `src/ui/screen.{h,c}`, `src/sim/campaign.{h,c}` | `ui_gate`, `screen_gate`, `campaign_gate` |
| F-025 | Options and bindings | `src/ui/screen.{h,c}`, `src/input/input.{h,c}`, `src/audio/audio.{h,c}` | `screen_gate`, `input_gate`, `audio_gate` |
| F-026 | Sprites, animation, lighting, and effects | `src/render/render.{h,c}`, `src/render/sprite.{h,c}`, `src/fmt/cgsr.{h,c}` | `present_parity_gate`, `sprite_gate`, `fmt_cgsr_gate` |
| F-027 | Music, speech, and sound effects | `src/audio/audio.{h,c}`, `src/fmt/media.{h,c}` | `audio_gate`, `fmt_media_gate` |
| F-028 | Movies and playback | `src/fmt/smk.{h,c}`, `src/fmt/media.{h,c}`, `src/ui/screen.{h,c}` | `smk_gate`, `fmt_media_gate`, `screen_gate` |
| F-029 | Fonts, text, and localization | `src/ui/locale.{h,c}`, `src/ui/ui.{h,c}`, `src/fmt/media.{h,c}` | `ui_gate`, `fmt_media_gate` |
| F-030 | Save compatibility and native persistence | `src/sim/persist.{h,c}`, `src/fmt/save.{h,c}` | `persist_gate`, `fmt_save_gate` |
| F-031 | Editor operations | `src/editor/editor.{h,c}`, `src/fmt/map.{h,c}` | `editor_gate`, `fmt_map_gate` |
| F-032 | Module selection and loading | `src/sim/catalog.{h,c}`, `src/sim/mp.{h,c}`, `src/editor/editor.{h,c}`, `src/fmt/def.{h,c}` | `catalog_gate`, `mp_gate`, `editor_gate`, `fmt_def_gate` |
| F-033 | Player capacity and roster | `src/sim/mp.{h,c}`, `src/sim/coop.{h,c}` | `mp_gate`, `coop_gate` |
| F-034 | Lobby and character management | `src/sim/mp.{h,c}`, `src/ui/screen.{h,c}` | `mp_gate`, `screen_gate` |
| F-035 | Multiplayer rules and session controls | `src/sim/mp.{h,c}`, `src/sim/coop.{h,c}` | `mp_gate`, `coop_gate` |
| F-036 | Player and session persistence | `src/sim/mp.{h,c}`, `src/sim/persist.{h,c}` | `mp_gate`, `persist_gate` |
| F-037 | Text, groups, and administration | `src/sim/mp.{h,c}`, `src/ui/screen.{h,c}` | `mp_gate`, `screen_gate` |
| F-038 | Mouse and keyboard input | `src/input/input.{h,c}`, `src/ui/screen.{h,c}` | `input_gate`, `screen_gate` |
| F-039 | Controller navigation and actions | `src/input/input.{h,c}`, `src/ui/screen.{h,c}`, `src/editor/editor.{h,c}` | `input_gate`, `screen_gate`, `editor_gate` |
| F-040 | Menu-only touch | `src/input/input.{h,c}`, `src/ui/screen.{h,c}` | `input_gate`, `screen_gate` |
| F-041 | Shared-screen local sessions | `src/sim/coop.{h,c}`, `src/sim/mp.{h,c}`, `src/input/input.{h,c}` | `coop_gate`, `mp_gate`, `input_gate` |
| F-042 | Screen guard, camera ownership, and HUD | `src/sim/coop.{h,c}`, `src/render/render.{h,c}`, `src/ui/ui.{h,c}` | `coop_gate`, `present_parity_gate`, `ui_gate` |
| F-043 | Standalone editor and packaging | `src/editor/editor.{h,c}`, `src/editor/editor_main.c` | `editor_gate`, `editor_cli_smoke` |

## Hardware blockers

`aio-remote status` reports `vim1s [OFFLINE]`. Physical VIM1S `OWN-5` remains open until `vim1s` is online. Pending checks are live Mali GLES2 verification, the thermal soak, and on-board four-seat and editor timing (`L4-06/07`, `L5-10b`).
