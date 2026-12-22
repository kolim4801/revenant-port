# Changelog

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
