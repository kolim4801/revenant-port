#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# L0-7 VIM1S slice (docs/VIM1S.md): one-shot aarch64/musl static cross-build
# plus `ctest` under qemu-aarch64 inside a VIM1S-class cgroup v2 sandbox
# (4 CPUs / 2 GiB — the S905Y4 board profile). Functional proxy only, never
# a perf sign-off (family rule). No Python, no /tmp builds.
#
#   sh tools/ci-arm64.sh                # configure + build + capped ctest
#   RVN_VIM1S_CGROUP= sh tools/ci-arm64.sh   # skip the cgroup (uncapped, warns)
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${RVN_ARM64_BUILD:-$ROOT/build-arm64-musl}
CROSS=${RVN_VIM1S_CROSS_ROOT:-/opt/vim1s-cross}
QEMU=$(command -v qemu-aarch64-static || command -v qemu-aarch64 || true)
[ -n "$QEMU" ] || { echo "ci-arm64: qemu-aarch64 not found (apt: qemu-user)"; exit 1; }

# --- configure + build (static musl, Cortex-A35 tune) -----------------------
cmake -S "$ROOT" -B "$BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DRVN_VIM1S_CROSS_ROOT="$CROSS" \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchain-aarch64-musl.cmake"
cmake --build "$BUILD"

"$CROSS/aarch64-linux-musl-cross/bin/aarch64-linux-musl-strip" \
    -o "$BUILD/revenantport.stripped" "$BUILD/revenantport"
echo "ci-arm64: stripped static binary: $(wc -c <"$BUILD/revenantport.stripped") bytes"
export RVN_STRIPPED_BIN="$BUILD/revenantport.stripped"

"$CROSS/aarch64-linux-musl-cross/bin/aarch64-linux-musl-strip" \
    -o "$BUILD/revenant-editor.stripped" "$BUILD/revenant-editor"
echo "ci-arm64: stripped static editor binary: $(wc -c <"$BUILD/revenant-editor.stripped") bytes"
export RVN_STRIPPED_EDITOR_BIN="$BUILD/revenant-editor.stripped"

# --- ctest inside the VIM1S-class cgroup ------------------------------------
# VIM1S class: 4x Cortex-A35 ~2 GHz => 400% CPU quota; 2 GiB RAM. qemu-user
# inside the cgroup bounds CPU + memory of every emulated test process.
run_ctest() {
    ctest --test-dir "$BUILD" --output-on-failure "$@"
}

CGROUP=${RVN_VIM1S_CGROUP-rvn-vim1s.slice}
CGDIR=/sys/fs/cgroup/$CGROUP
if [ -n "$CGROUP" ] && [ -f /sys/fs/cgroup/cgroup.controllers ] && mkdir "$CGDIR" 2>/dev/null; then
    # Controllers must be enabled on the root for children to get the files.
    echo +cpu +memory > /sys/fs/cgroup/cgroup.subtree_control 2>/dev/null || true
    if [ -f "$CGDIR/cpu.max" ]; then
        echo "${RVN_VIM1S_CPU_MAX-400000 100000}" > "$CGDIR/cpu.max"
        echo "${RVN_VIM1S_MEM_MAX-2147483648}" > "$CGDIR/memory.max"
        echo "ci-arm64: ctest under cgroup $CGROUP (cpu.max=$(cat "$CGDIR/cpu.max") memory.max=$(cat "$CGDIR/memory.max"))"
        sh -c 'echo $$ > "$2/cgroup.procs" && exec ctest --test-dir "$1" --output-on-failure' \
            sh "$BUILD" "$CGDIR"
    else
        echo "ci-arm64: WARN cgroup v2 controllers unavailable — running uncapped"
        run_ctest
    fi
elif [ -n "$CGROUP" ] && [ -f "$CGDIR/cpu.max" ]; then
    # Group already exists from a previous run — reuse it, re-apply limits.
    echo "${RVN_VIM1S_CPU_MAX-400000 100000}" > "$CGDIR/cpu.max"
    echo "${RVN_VIM1S_MEM_MAX-2147483648}" > "$CGDIR/memory.max"
    echo "ci-arm64: ctest under existing cgroup $CGROUP (cpu.max=$(cat "$CGDIR/cpu.max") memory.max=$(cat "$CGDIR/memory.max"))"
    sh -c 'echo $$ > "$2/cgroup.procs" && exec ctest --test-dir "$1" --output-on-failure' \
        sh "$BUILD" "$CGDIR"
else
    echo "ci-arm64: WARN no cgroup sandbox — running uncapped"
    run_ctest
fi

# --- board-smoke reference lines (must MATCH on the VIM1S, docs/VIM1S.md) ---
echo "ci-arm64: board-smoke reference (host/qemu):"
"$QEMU" "$BUILD/revenantport" --replay 64 2>/dev/null | grep '^REPLAY'
"$QEMU" "$BUILD/revenantport" --ticks 60 \
    --settings "$ROOT/tests/fixtures/settings.ini" 2>/dev/null | grep '^RESULT'
"$QEMU" "$BUILD/revenant-editor" --ticks 5 \
    --settings "$ROOT/tests/fixtures/settings.ini" 2>/dev/null | grep '^EDITOR_RESULT'
