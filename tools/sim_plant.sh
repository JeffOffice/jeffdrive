#!/bin/sh
# The planted-bug run: proves the old simulator checks still fail when they must. For each old check, one run of
# drivesim with --plant <check> makes ONE disk or bucket edit (see Options::plant in tests/sim/sim.h) and the run must
# fail with that check's own name and message. A check that does not fail, or a run that fails in another check, is
# a plant that was not caught. One line per check:
#   plant <check>: FAILED AS IT MUST (<the check's message>)
#   plant <check>: NOT CAUGHT [(failed in <other check>: <message>)]
# then "sim_plant: OK" or "sim_plant: FAILED"; exits 1 unless every plant was caught.
#
# Usage: tools/sim_plant.sh [--seed N] [--steps N] [--jobs N] [--timeout SECONDS] [--plain]
#   --seed     the one seed every plant runs on (default 5; it runs encrypted, so the secrecy plant applies. Seeds 5, 6, and 7 catch all eleven; on some seeds the restore plant finds no restore step that reaches its comparison, or an earlier fault keeps the drive from converging, and the line says NOT CAUGHT)
#   --steps    steps per run (default 2000; the plants are made at the final check, the restore plant at the first restore step that is checked)
#   --jobs     runs at once (default 8, at most 8)
#   --timeout  seconds one run may take (default 1200)
#   --plain    run the seed on an unencrypted drive (the secrecy plant then cannot apply and is reported NOT CAUGHT)
# Memory and time caps are those of tools/sim.sh (4G per run, 16G for the build, timeout -k 10).
root=$(cd "$(dirname "$0")/.." && pwd)
seed=5; steps=2000; jobs=8; limit=1200; mode="--encrypted"
plants="vanish journal same state history pieces temp quiet join secrecy restore"

if [ "$1" = "--run-one" ]; then
    # internal: one plant. Arguments: check seed steps limit mode
    check=$2; seed=$3; steps=$4; limit=$5; mode=$6
    out="$root/build/sim/plant-$seed"
    cap=""
    if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=4G"; fi
    rm -rf "$out/$check.dir"
    $cap timeout -k 10 "$limit" "$root/build/sim-bin/drivesim" --seed "$seed" --steps "$steps" --devices $((2 + seed % 4)) \
        $mode --plant "$check" --dir "$out/$check.dir" 2>&1 | tail -c 100000 >"$out/$check.log"
    rm -rf "$out/$check.dir"
    exit 0
fi

while [ $# -gt 0 ]; do
    case "$1" in
        --seed) seed=$2; shift 2 ;;
        --steps) steps=$2; shift 2 ;;
        --jobs) jobs=$2; shift 2 ;;
        --timeout) limit=$2; shift 2 ;;
        --plain) mode="--plain"; shift ;;
        *) echo "sim_plant.sh: unknown option $1" >&2; exit 2 ;;
    esac
done
[ "$jobs" -gt 8 ] && jobs=8

bin="$root/build/sim-bin"
mkdir -p "$bin" "$root/build/sim/plant-$seed" || exit 1
launcher=""
if command -v ccache >/dev/null 2>&1; then launcher="-DCMAKE_CXX_COMPILER_LAUNCHER=ccache"; fi
cap=""
if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=16G"; fi
if [ ! -f "$bin/build.ninja" ]; then
    cmake -S "$root" -B "$bin" -G Ninja -DCMAKE_BUILD_TYPE=Release $launcher >"$bin/configure.log" 2>&1 || { tail -n 20 "$bin/configure.log"; echo "sim_plant: CONFIGURE FAILED"; exit 1; }
fi
$cap ninja -C "$bin" -j8 drivesim >"$bin/build.log" 2>&1 || { tail -n 20 "$bin/build.log"; echo "sim_plant: BUILD FAILED"; exit 1; }

out="$root/build/sim/plant-$seed"
rm -f "$out"/*.log
echo $plants | tr ' ' '\n' | xargs -P "$jobs" -I{} sh "$0" --run-one {} "$seed" "$steps" "$limit" "$mode"

failed=0
for c in $plants; do
    log="$out/$c.log"
    head=$(grep -m1 '^FAILED' "$log" 2>/dev/null)
    got=$(echo "$head" | sed -n 's/.* check=\([^ ]*\).*/\1/p')
    msg=$(grep -A1 -m1 '^FAILED' "$log" 2>/dev/null | sed -n 2p | sed 's/^ *//' | cut -c1-200)
    if [ "$got" = "$c" ]; then
        echo "plant $c: FAILED AS IT MUST ($msg)"
    elif [ -n "$got" ]; then
        echo "plant $c: NOT CAUGHT (failed in $got: $msg)"; failed=$((failed + 1))
    else
        echo "plant $c: NOT CAUGHT"; failed=$((failed + 1))
    fi
done
if [ "$failed" -eq 0 ]; then
    rm -rf "$out"
    echo "sim_plant: OK"
else
    echo "sim_plant: FAILED"
    exit 1
fi
