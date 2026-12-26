# SPDX-License-Identifier: GPL-3.0-or-later
# ctest harness (L0-1). Plain C11 tests, no framework: the CHECK macro
# returns nonzero on first failure (NDEBUG-safe, unlike assert()).
add_executable(test_components test_components.c)
target_include_directories(test_components PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_components PRIVATE
  rvn_core rvn_platform rvn_render rvn_fmt rvn_sim rvn_ai rvn_ui rvn_input
  rvn_vfs rvn_audio rvn_editor)
add_test(NAME components COMMAND test_components)

# L0-2 core gate: logging filter, bounded INI settings, pure fixed-tick clock.
add_executable(test_core test_core.c)
target_include_directories(test_core PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_core PRIVATE rvn_core)
add_test(NAME core COMMAND test_core)

# L0-3 render gate: SDL-free scene API composes the test pattern bit-exactly
# (double compose memcmp + golden FNV-1a/64 digests at 640x480 and 800x600);
# present contracts checked windowless (AUTO degrades to null).
add_executable(test_render test_render.c)
target_include_directories(test_render PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_render PRIVATE rvn_render rvn_platform rvn_core)
add_test(NAME render_pattern_gate COMMAND test_render)

# L0-3 present smoke: the headless binary composes and presents every tick
# through the AUTO chain — dummy video resolves to the software backend.
add_test(NAME render_present_smoke
  COMMAND revenantport --ticks 5
          --settings ${CMAKE_SOURCE_DIR}/tests/fixtures/settings.ini)
set_tests_properties(render_present_smoke PROPERTIES
  PASS_REGULAR_EXPRESSION "RESULT ticks=5 rate=30 present=sw frames=5")

# L0-5 determinism gate: FNV-1a/64 KATs + canonical folding, seeded
# splitmix64 (golden sequence, unbiased bound) and the sim trajectory
# contract (same seed+commands => identical digest, different seed/input
# => different digest).
add_executable(test_sim test_sim.c)
target_include_directories(test_sim PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_sim PRIVATE rvn_sim rvn_input rvn_core)
add_test(NAME sim_determinism_gate COMMAND test_sim)

# L0-5 replay gate: the binary runs a fixed scripted input stream through
# the FULL input pipeline twice — identical inputs must yield an identical
# trajectory digest (MATCH); a control-seed pass must diverge. The VIM1S
# board smoke (L0-7) matches this REPLAY line on the board.
add_test(NAME replay_gate COMMAND revenantport --replay 64)
set_tests_properties(replay_gate PROPERTIES
  PASS_REGULAR_EXPRESSION "REPLAY ticks=64 .* MATCH")
add_test(NAME replay_gate_single_tick COMMAND revenantport --replay 1)
set_tests_properties(replay_gate_single_tick PROPERTIES
  PASS_REGULAR_EXPRESSION "REPLAY ticks=1 .* MATCH")

# L0-6 coop gate: shared-screen camera-owner policy (initial owner, transfer
# request/accept at the tick boundary, death freeze + lowest-ID successor,
# pause/recover), leash math (view-edge clipping with retained tangential
# motion, wall contacts are no leash alters, owner-waits leader rule,
# knockback parity), door semantics (never closes onto a body, scripted
# split detection without regroup teleport), per-player HUD slots and the
# full-session fold into the deterministic sim digest.
add_executable(test_coop test_coop.c)
target_include_directories(test_coop PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_coop PRIVATE rvn_sim rvn_input rvn_core)
add_test(NAME coop_gate COMMAND test_coop)

# L0-4 input gate: multi-seat registry (adoption, no stealing, pause +
# re-adoption), data-driven bindings with the INI overlay fixture and the
# D-003a touch guard, SDL_TOUCH_MOUSEID filtering, held-state clearing across
# context switches, tick-stamped edges and pipeline determinism. The SDL
# adapter tests need SDL headers, but never SDL_Init (crafted SDL_Events).
add_executable(test_input test_input.c)
target_include_directories(test_input PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_input PRIVATE rvn_input rvn_core PkgConfig::SDL2)
target_compile_definitions(test_input PRIVATE
  RVN_FIXTURE_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures")
add_test(NAME input_gate COMMAND test_input)

# L0-2 platform gates: the real binary boots SDL2 (dummy video in headless
# mode — no display needed), runs the fixed-tick loop and prints the
# machine-readable RESULT line the board smoke (L0-7) will match against.
add_test(NAME platform_headless_smoke
  COMMAND revenantport --ticks 60
          --settings ${CMAKE_SOURCE_DIR}/tests/fixtures/settings.ini)
set_tests_properties(platform_headless_smoke PROPERTIES
  PASS_REGULAR_EXPRESSION "RESULT ticks=60 rate=30")
add_test(NAME platform_headless_defaults
  COMMAND revenantport --ticks 3
          --settings ${CMAKE_SOURCE_DIR}/tests/fixtures/missing.ini)
set_tests_properties(platform_headless_defaults PROPERTIES
  PASS_REGULAR_EXPRESSION "RESULT ticks=3 rate=30")
add_test(NAME platform_usage_error COMMAND revenantport --bogus)
set_tests_properties(platform_usage_error PROPERTIES WILL_FAIL TRUE)

# Family rule (AGENTS.md rule 4): C11 only — no C++ sources under src/ or tests/.
add_test(NAME no_cxx
  COMMAND ${CMAKE_COMMAND} -DRVN_ROOT=${CMAKE_SOURCE_DIR}
          -P ${CMAKE_SOURCE_DIR}/cmake/no_cxx.cmake)

# Clean-room scan (AGENTS.md rule 1) as part of every ctest run, label "clean".
add_test(NAME check_clean
  COMMAND /bin/sh ${CMAKE_SOURCE_DIR}/tools/check-clean.sh ${CMAKE_SOURCE_DIR})
set_tests_properties(check_clean PROPERTIES LABELS "clean")

# perf-check anchor (label "perf", MASTER-PLAN §7): the VIM1S budget table
# must stay documented; real budget measurements attach from L2 on.
add_test(NAME perf_budgets_documented
  COMMAND ${CMAKE_COMMAND} -DRVN_ROOT=${CMAKE_SOURCE_DIR}
          -P ${CMAKE_SOURCE_DIR}/cmake/perf_budgets.cmake)
set_tests_properties(perf_budgets_documented PROPERTIES LABELS "perf")

include(CheckCSourceCompiles)
set(CMAKE_REQUIRED_LINK_OPTIONS "LINKER:--wrap=malloc")
check_c_source_compiles("
#include <stdlib.h>
void *__real_malloc(size_t n);
void *__wrap_malloc(size_t n) { return __real_malloc(n); }
int main(void) { void *p = malloc(1); free(p); return !p; }
" RVN_HAVE_WRAP_MALLOC)
unset(CMAKE_REQUIRED_LINK_OPTIONS)

add_executable(test_vfs test_vfs.c)
target_link_libraries(test_vfs PRIVATE rvn_vfs rvn_core)
if(RVN_HAVE_WRAP_MALLOC)
  target_link_options(test_vfs PRIVATE "LINKER:--wrap=malloc")
  target_compile_definitions(test_vfs PRIVATE RVN_TEST_WRAP_MALLOC=1)
endif()
target_compile_definitions(test_vfs PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/tmp_vfs")
add_test(NAME vfs_gate COMMAND test_vfs)

add_executable(test_fmt_map test_fmt_map.c)
target_link_libraries(test_fmt_map PRIVATE rvn_fmt rvn_vfs rvn_core)
add_test(NAME fmt_map_gate COMMAND test_fmt_map)
add_executable(test_fmt_cgsr test_fmt_cgsr.c)
target_link_libraries(test_fmt_cgsr PRIVATE rvn_fmt rvn_vfs rvn_core)
add_test(NAME fmt_cgsr_gate COMMAND test_fmt_cgsr)
add_executable(test_fmt_def test_fmt_def.c)
target_link_libraries(test_fmt_def PRIVATE rvn_fmt rvn_vfs rvn_core)
add_test(NAME fmt_def_gate COMMAND test_fmt_def)
add_executable(test_fmt_save test_fmt_save.c)
target_link_libraries(test_fmt_save PRIVATE rvn_fmt rvn_vfs rvn_core)
add_test(NAME fmt_save_gate COMMAND test_fmt_save)

add_executable(test_fmt_media test_fmt_media.c)
target_link_libraries(test_fmt_media PRIVATE rvn_fmt rvn_vfs rvn_core)
add_test(NAME fmt_media_gate COMMAND test_fmt_media)

add_executable(test_world test_world.c)
target_link_libraries(test_world PRIVATE rvn_sim rvn_render rvn_platform rvn_fmt rvn_vfs rvn_core)
target_compile_definitions(test_world PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/tmp_world")
add_test(NAME world_gate COMMAND test_world)

add_executable(test_catalog test_catalog.c)
target_link_libraries(test_catalog PRIVATE rvn_sim rvn_core)
target_compile_definitions(test_catalog PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/tmp_catalog")
add_test(NAME catalog_gate COMMAND test_catalog)

add_executable(test_walkmap test_walkmap.c)
target_link_libraries(test_walkmap PRIVATE rvn_sim rvn_core)
target_compile_definitions(test_walkmap PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_tmp_walkmap")
add_test(NAME walkmap_gate COMMAND test_walkmap)

add_executable(test_nav test_nav.c)
target_link_libraries(test_nav PRIVATE rvn_sim rvn_render rvn_platform rvn_core)
target_compile_definitions(test_nav PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_tmp_nav")
add_test(NAME nav_gate COMMAND test_nav)

add_executable(test_sprite test_sprite.c)
target_link_libraries(test_sprite PRIVATE rvn_render rvn_sim rvn_platform rvn_core)
target_compile_definitions(test_sprite PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_tmp_sprite")
add_test(NAME sprite_gate COMMAND test_sprite)

add_executable(test_ui test_ui.c)
target_link_libraries(test_ui PRIVATE rvn_ui rvn_render rvn_platform rvn_fmt rvn_vfs rvn_core)
target_compile_definitions(test_ui PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_tmp_ui")
add_test(NAME ui_gate COMMAND test_ui)

add_executable(test_combat test_combat.c)
target_link_libraries(test_combat PRIVATE rvn_sim rvn_fmt rvn_vfs rvn_core)
add_test(NAME combat_gate COMMAND test_combat)

add_executable(test_spell test_spell.c)
target_link_libraries(test_spell PRIVATE rvn_sim rvn_fmt rvn_vfs rvn_core)
add_test(NAME spell_gate COMMAND test_spell)

add_executable(test_item test_item.c)
target_link_libraries(test_item PRIVATE rvn_sim rvn_fmt rvn_vfs rvn_core)
add_test(NAME item_gate COMMAND test_item)

add_executable(test_ai test_ai.c)
target_link_libraries(test_ai PRIVATE rvn_sim rvn_ai rvn_fmt rvn_vfs rvn_core)
add_test(NAME ai_gate COMMAND test_ai)

add_executable(test_script test_script.c)
target_link_libraries(test_script PRIVATE rvn_sim rvn_fmt rvn_vfs rvn_core)
add_test(NAME script_gate COMMAND test_script)

add_executable(test_persist test_persist.c)
target_link_libraries(test_persist PRIVATE rvn_sim rvn_fmt rvn_vfs rvn_core)
target_compile_definitions(test_persist PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_tmp_persist")
add_test(NAME persist_gate COMMAND test_persist)

add_executable(test_screen test_screen.c)
target_link_libraries(test_screen PRIVATE rvn_ui rvn_sim rvn_input rvn_render rvn_platform rvn_core)
add_test(NAME screen_gate COMMAND test_screen)

add_executable(test_campaign test_campaign.c)
target_link_libraries(test_campaign PRIVATE rvn_sim rvn_fmt rvn_vfs rvn_core)
target_compile_definitions(test_campaign PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_tmp_campaign")
add_test(NAME campaign_gate COMMAND test_campaign)
add_executable(test_audio test_audio.c)
target_link_libraries(test_audio PRIVATE rvn_audio rvn_fmt rvn_vfs rvn_core)
add_test(NAME audio_gate COMMAND test_audio)
add_executable(test_smk test_smk.c)
target_link_libraries(test_smk PRIVATE rvn_fmt rvn_core)
add_test(NAME smk_gate COMMAND test_smk)
add_executable(test_present_parity test_present_parity.c)
target_link_libraries(test_present_parity PRIVATE
  rvn_ui rvn_render rvn_platform rvn_fmt rvn_vfs rvn_core m)
add_test(NAME present_parity_gate COMMAND test_present_parity)

add_executable(test_actor3d test_actor3d.c)
target_link_libraries(test_actor3d PRIVATE
  rvn_ui rvn_render rvn_platform rvn_fmt rvn_vfs rvn_core m)
add_test(NAME actor3d_gate COMMAND test_actor3d)

add_executable(test_mp test_mp.c)
target_link_libraries(test_mp PRIVATE rvn_sim rvn_fmt rvn_vfs rvn_core m)
target_compile_definitions(test_mp PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_tmp_mp")
add_test(NAME mp_gate COMMAND test_mp)

add_executable(test_editor test_editor.c)
target_link_libraries(test_editor PRIVATE rvn_editor rvn_sim rvn_fmt rvn_vfs rvn_core)
target_compile_definitions(test_editor PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_tmp_editor")
add_test(NAME editor_gate COMMAND test_editor)

add_executable(test_endless_core test_endless_core.c)
target_link_libraries(test_endless_core PRIVATE rvn_editor rvn_sim rvn_render rvn_platform rvn_fmt rvn_vfs rvn_core m)
target_compile_definitions(test_endless_core PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_tmp_endless_core")
add_test(NAME endless_core_gate COMMAND test_endless_core)

add_executable(test_endless_dungeon test_endless_dungeon.c)
target_link_libraries(test_endless_dungeon PRIVATE rvn_editor rvn_sim rvn_render rvn_platform rvn_fmt rvn_vfs rvn_core m)
target_compile_definitions(test_endless_dungeon PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_tmp_endless_dungeon")
add_test(NAME endless_dungeon_gate COMMAND test_endless_dungeon)
add_executable(test_endless_endgame test_endless_endgame.c)
target_link_libraries(test_endless_endgame PRIVATE
  rvn_editor rvn_ui rvn_sim rvn_render rvn_platform rvn_fmt rvn_vfs rvn_input rvn_core m)
target_compile_definitions(test_endless_endgame PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_tmp_endless_endgame")
add_test(NAME endless_endgame_gate COMMAND test_endless_endgame)

add_executable(test_runtime_live test_runtime_live.c ${CMAKE_SOURCE_DIR}/src/app_runtime.c)
target_link_libraries(test_runtime_live PRIVATE
  rvn_editor rvn_audio rvn_ui rvn_sim rvn_ai rvn_render rvn_platform rvn_fmt rvn_vfs rvn_input rvn_core m)
target_compile_definitions(test_runtime_live PRIVATE
  RVN_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_tmp_runtime_live")
add_test(NAME runtime_live_gate COMMAND test_runtime_live)

add_test(NAME editor_cli_smoke
  COMMAND revenant-editor --ticks 5
          --settings ${CMAKE_SOURCE_DIR}/tests/fixtures/settings.ini)
set_tests_properties(editor_cli_smoke PROPERTIES
  PASS_REGULAR_EXPRESSION "EDITOR_RESULT ticks=5 frames=5")
add_test(NAME editor_cli_usage_error COMMAND revenant-editor --bogus)
set_tests_properties(editor_cli_usage_error PROPERTIES WILL_FAIL TRUE)

add_executable(test_perf_budget test_perf_budget.c)
target_link_libraries(test_perf_budget PRIVATE
  rvn_editor rvn_ui rvn_sim rvn_render rvn_platform rvn_fmt rvn_vfs rvn_core m)
add_test(NAME perf_budget_gate COMMAND test_perf_budget)
set_tests_properties(perf_budget_gate PROPERTIES LABELS "perf")

add_executable(test_vfx test_vfx.c)
target_link_libraries(test_vfx PRIVATE rvn_render rvn_sim rvn_fmt rvn_vfs rvn_core m)
add_test(NAME vfx_gate COMMAND test_vfx)

add_executable(test_boss test_boss.c)
target_link_libraries(test_boss PRIVATE rvn_sim rvn_fmt rvn_vfs rvn_core m)
add_test(NAME boss_gate COMMAND test_boss)

add_executable(test_smoothness test_smoothness.c)
target_link_libraries(test_smoothness PRIVATE rvn_render rvn_audio rvn_sim rvn_platform rvn_fmt rvn_vfs rvn_core m)
add_test(NAME smoothness_gate COMMAND test_smoothness)
add_executable(test_ai_script_parity test_ai_script_parity.c)
target_link_libraries(test_ai_script_parity PRIVATE rvn_ui rvn_render rvn_sim rvn_ai rvn_platform rvn_fmt rvn_vfs rvn_core m)
add_test(NAME ai_script_parity_gate COMMAND test_ai_script_parity)

# Cross-ctest (L0-7): tests that execute HOST tools (sh scripts, cmake -P)
# must not go through CMAKE_CROSSCOMPILING_EMULATOR — only target binaries
# run under qemu-aarch64; /bin/sh and the cmake binary are x86_64 here.
if(CMAKE_CROSSCOMPILING)
  set_property(TARGET test_boss test_walkmap test_sprite test_nav test_ui test_combat test_coop test_editor
    test_perf_budget test_vfx test_spell test_item test_ai test_script test_persist test_screen test_campaign
    test_audio test_smk test_present_parity test_actor3d test_mp test_endless_core test_endless_dungeon
    test_endless_endgame test_runtime_live test_smoothness test_ai_script_parity
    PROPERTY CROSSCOMPILING_EMULATOR
    "${CMAKE_CROSSCOMPILING_EMULATOR}")
  foreach(t no_cxx check_clean perf_budgets_documented)
    set_tests_properties(${t} PROPERTIES CROSSCOMPILING_EMULATOR "")
  endforeach()
endif()
