# Changelog

## v1.0.1 (2026-12-26)

- Added retail `.sav` and `.chr` mid-campaign import/export, parsing and rewriting
  embedded player names, levels, coordinates, facing, stats, skills, gold and
  item records while preserving retail binary tails verbatim. Added `newgame.sav`
  template capture and `--import-sav`, `--export-sav`, `--import-chr`, and
  `--export-chr` flags.
- Hardened MAP record editing: reject destructive deletion or duplication of
  read-only v1, non-editable, tombstone, trailed, or trailer-owned child records;
  preserve full extra entity body payloads and header fields when duplicating
  editable records.
- Handle cross-level `POS`, `STAT` (`HEALTH`/`MANA`/`STAMINA`/`LEVEL`), and `INV`
  VM events. Preserve unspent stat and skill points and poison timers across
  snapshot save/load; fix hero name self-aliasing in `rvn_combatant_init` and
  resynchronize live combatant stats, equipment bonuses, and visuals after load.
- Added strictly local shared-screen versus mode with a leash and zero networking:
  `MP_LOBBY` Co-op, Versus, and Duel/PK rulesets, PvP melee and spell targeting,
  K/D HUD counters, corpse gold drops and looting, automatic respawn, and retail
  Deathmatch `.rvm`/`.chr` roster loading (`--versus`, `--mp-module`).
- Reported verification: 52/52 CTest gates passed on x86_64 Release, x86_64
  ASan+UBSan, and ARM64 musl/QEMU under the VIM1S cgroup profile, with matching
  cross-architecture determinism digests and retail data checks.

## v1.0.0 (2026-12-26) — Stable Release

- Batch A1–A20 restored retail poison and daylight rules, crossbow equipment
  masks, spell descriptions, kill XP, `PLAYERLEVEL` synchronization, and shop
  sell prices. Added spell and item hover tooltips and preserved quick-orb
  bindings across saves and loads.
- Stage B improved movement and presentation with collision-safe ramps and
  corner sliding, camera snaps on teleport, eased fades, and an audio soft limiter.
- Stage C reduced bloom work, skipped reverb on silent input, and sped up the
  2×2 automap blit while preserving output.
- Live VIM1S Mali-G31 measurements reached 63–65.5 FPS typical and
  48.1–48.7 FPS under stress. Reported CTest results were 52/52 with both synthetic
  and retail data.
- Added a clean-room installer that verifies user-supplied GOG 1.22L data,
  installs the release binaries on request, and retains settings on uninstall.

## v0.2.1 (2026-12-22)

- Improved leg and character animation fluidity: fixed the missing-`T` keyframe
  cursor in `i3d_local_trs()`, replaced Euler lerp with ZYX quaternion shortest-arc
  SLERP to prevent 180° hip spins, cached O(1) closed-loop frame wrapping (`walkf`),
  preserved locomotion stride phase, added a `-4.5f` opaque actor foot depth bias,
  and smoothed movement hold and ramp.
- Improved world lightmaps and lighting parity: gated light records to `0x09` to
  eliminate bogus `MonsterGen` lights, replaced single-pixel `zbuf` normals with
  discontinuity-aware multi-tap gradients, removed 2x2 subsampling for per-pixel
  lighting, calibrated `area.def` ambient, gamma, and attenuation, raised the light
  cap to 64, and used two-pass light collection with overflow-safe `light.z + 64`
  clamping.
- Improved spell and VFX parity: added state-local multi-state script frame offsets,
  expanded particle, emitter, and script limits, quoted `#particle` lookup, sphere
  emitters, rotation, trails, `relvel`, and `vapor` fallback; added bilinear
  additive and alpha filtering clamped to `uv_rect` with premultiplied black-key
  alpha, 18-tick projectile explode bursts, beam tiling, and centered procedural
  spell models. Fixed Heal, Cure, Revive, and Drain semantics, including capped
  drain recovery, dead-target rejection before spending mana, and revive animation
  reset. Added canonical AoE resistance, pre-reserved `WAIT`/`RANGEDAMAGE` delayed
  pulse scheduling with stable target identity tracking, and `ATTACHMULTIPLE` and
  `Meteor Storm` support.

## v0.2.0 (2026-12-22)

- Reproduced 1:1 1999 retail VFX for the Keep summoning chamber (`gvortex`),
  spells, directional combat impacts, and flickering torches.
- Added the VFX renderer (`src/render/vfx.{h,c}`), CGSR effect decoding
  (`src/fmt/cgsr.{h,c}`), and integration with spells, the runtime, and scripts.
- Added `test_vfx`, bringing the reported CTest result to 49/49.
- Added clean-room public source export and deterministic release packaging scripts.

## v0.1.0 (2026-12-09)

- Initial playable native 64-bit C11 and SDL2 release with v8 story and quest
  script parity, 3D Z-buffer occlusion, the 1999 HUD and area lighting, and
  smooth 360° steering.
- Shipped four-hero local co-op, `revenant-editor`, and opt-in Endless Mode.
- Recorded 48/48 passing CTest cases.
