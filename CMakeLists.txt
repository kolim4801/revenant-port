# SPDX-License-Identifier: GPL-3.0-or-later
# revenantport build: C11, CMake + Ninja, family warn level.
# The src/ tree mirrors MASTER-PLAN §6 1:1 — one static lib per component.
cmake_minimum_required(VERSION 3.20)
project(revenantport VERSION 1.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(RVN_SANITIZE "ASan+UBSan" OFF)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-Wall -Wextra -Wpedantic)
  if(RVN_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
  endif()
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)

set(RVN_COMPONENTS core platform render fmt sim ai ui input vfs audio editor)

foreach(comp IN LISTS RVN_COMPONENTS)
  add_library(rvn_${comp} STATIC src/${comp}/${comp}.c)
  target_include_directories(rvn_${comp} PUBLIC src)
endforeach()

# L0-6 coop session layer lives beside the sim core (MASTER-PLAN §5/§6).
target_sources(rvn_sim PRIVATE src/sim/coop.c src/sim/world.c src/sim/catalog.c src/sim/walkmap.c
    src/sim/boss.c
    src/sim/combat.c
    src/sim/spell.c
    src/sim/item.c
  src/sim/nav.c
  src/sim/script.c
  src/sim/persist.c src/sim/campaign.c src/sim/mp.c
  src/sim/endless_persist.c src/sim/endless_loot.c
  src/sim/endless_world.c src/sim/endless_stitcher.c
  src/sim/endless_endgame.c src/sim/endless_ranked.c)
target_sources(rvn_fmt PRIVATE src/fmt/map.c src/fmt/cgsr.c src/fmt/def.c src/fmt/save.c
  src/fmt/media.c src/fmt/smk.c)
target_sources(rvn_render PRIVATE src/render/sprite.c src/render/actor3d.c src/render/vfx.c)
target_sources(rvn_ui PRIVATE src/ui/screen.c src/ui/locale.c src/ui/hud_art.c)
add_library(rvn_codecs STATIC src/audio/codecs.c src/audio/codec_vorbis.c)
target_include_directories(rvn_codecs PRIVATE src)
target_compile_options(rvn_codecs PRIVATE -w)
target_link_libraries(rvn_codecs PUBLIC m)

# Dependency wiring per MASTER-PLAN §6 (L0-1: link graph only, no logic yet).
# platform owns SDL2; multiplayer is local couch coop only (AGENTS.md rule 3)
# — there is deliberately no net component.
target_link_libraries(rvn_platform PUBLIC PkgConfig::SDL2 rvn_core)
target_link_libraries(rvn_vfs PUBLIC rvn_core)
target_link_libraries(rvn_fmt PUBLIC rvn_core m)
target_link_libraries(rvn_render PUBLIC rvn_fmt rvn_vfs rvn_core m
  PRIVATE PkgConfig::SDL2)
target_link_libraries(rvn_ai PUBLIC rvn_fmt rvn_core m)
target_link_libraries(rvn_sim PUBLIC rvn_ai rvn_fmt rvn_vfs rvn_input rvn_core m)
target_link_libraries(rvn_ui PUBLIC rvn_sim rvn_render rvn_core m)
target_link_libraries(rvn_input PUBLIC rvn_core m PRIVATE PkgConfig::SDL2)
target_link_libraries(rvn_audio PUBLIC rvn_fmt rvn_vfs rvn_core m PRIVATE rvn_codecs PkgConfig::SDL2)
target_link_libraries(rvn_editor PUBLIC rvn_sim rvn_fmt rvn_ui rvn_render rvn_core m)

add_executable(revenantport src/main.c src/app_runtime.c)
target_link_libraries(revenantport PRIVATE
  rvn_editor rvn_ui rvn_sim rvn_ai rvn_audio rvn_platform rvn_render rvn_fmt
  rvn_vfs rvn_input rvn_core m)

add_executable(revenant-editor src/editor/editor_main.c)
target_link_libraries(revenant-editor PRIVATE
  rvn_editor rvn_ui rvn_sim rvn_render rvn_platform rvn_fmt rvn_vfs rvn_input rvn_core m)

enable_testing()
add_subdirectory(tests)

add_custom_target(check-clean
  COMMAND /bin/sh ${CMAKE_SOURCE_DIR}/tools/check-clean.sh ${CMAKE_SOURCE_DIR}
  USES_TERMINAL)
add_custom_target(perf-check
  COMMAND ${CMAKE_CTEST_COMMAND} --test-dir ${CMAKE_BINARY_DIR} -L perf --output-on-failure
  USES_TERMINAL)
