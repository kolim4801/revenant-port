# SPDX-License-Identifier: GPL-3.0-or-later
#
# CMake toolchain file: cross-compile revenantport for aarch64 Linux (Khadas
# VIM1S — Amlogic S905Y4, 4x Cortex-A35, docs/VIM1S.md) from an x86_64 host,
# fully STATIC against musl + the static headless SDL2 build for the board.
# Test binaries run under qemu-aarch64 user emulation so `ctest` works on the
# host. This is the functional / portability proxy for the board — perf
# numbers are NEVER signed off from qemu (family rule, realmrun VIM1S.md);
# budget sign-off happens on the real board (MASTER-PLAN §7).
#
# Usage:
#   sh tools/ci-arm64.sh                        # one-shot: build + capped ctest
#   cmake -S . -B build-arm64-musl -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64-musl.cmake
#
# Expects (see docs/VIM1S.md §3 for provenance + rebuild recipe):
#   $RVN_VIM1S_CROSS_ROOT/aarch64-linux-musl-cross/  musl.cc GCC (static libc)
#   $RVN_VIM1S_CROSS_ROOT/sdl2-musl/                 static SDL2 install
#   qemu-user (qemu-aarch64) on the host

set(_rvn_vim1s_cross_default "$ENV{RVN_VIM1S_CROSS_ROOT}")
if(_rvn_vim1s_cross_default STREQUAL "")
    set(_rvn_vim1s_cross_default "/opt/vim1s-cross")
endif()
set(RVN_VIM1S_CROSS_ROOT "${_rvn_vim1s_cross_default}" CACHE PATH
    "VIM1S cross root: musl toolchain + static SDL2 (docs/VIM1S.md)")
unset(_rvn_vim1s_cross_default)

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(RVN_MUSL_CROSS ${RVN_VIM1S_CROSS_ROOT}/aarch64-linux-musl-cross)
set(RVN_SDL2_MUSL  ${RVN_VIM1S_CROSS_ROOT}/sdl2-musl)

set(CMAKE_C_COMPILER ${RVN_MUSL_CROSS}/bin/aarch64-linux-musl-gcc)

# Fully static binaries: no dynamic loader or libc deps on the board.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")

# Tune for the VIM1S' Cortex-A35 (plain armv8-a code — qemu-aarch64 runs it).
option(RVN_TUNE_A35 "Tune code for Cortex-A35 (VIM1S)" ON)
if(RVN_TUNE_A35)
    string(APPEND CMAKE_C_FLAGS_INIT " -mcpu=cortex-a35")
endif()

# Steer find_* at the target trees only; host tools (cmake, ninja, pkg-config)
# keep being used.
set(CMAKE_FIND_ROOT_PATH ${RVN_MUSL_CROSS}/aarch64-linux-musl ${RVN_SDL2_MUSL})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# The root CMakeLists finds SDL2 via pkg_check_modules(sdl2): point the host
# pkg-config at the aarch64 static install (its .pc prefix is fixed to the
# copy, so -I/-L flags resolve inside it).
set(ENV{PKG_CONFIG_PATH} ${RVN_SDL2_MUSL}/lib/pkgconfig)

# Static musl binaries are self-contained — plain qemu-aarch64, no -L prefix.
find_program(RVN_QEMU_AARCH64 NAMES qemu-aarch64-static qemu-aarch64)
if(RVN_QEMU_AARCH64)
    set(CMAKE_CROSSCOMPILING_EMULATOR "${RVN_QEMU_AARCH64}")
endif()
