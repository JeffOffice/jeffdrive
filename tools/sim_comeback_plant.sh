#!/bin/sh
# The planted-bug run for the promise "no-comeback": builds drivesim from an engine WITHOUT the rules that keep a deleted file from coming
# back after a computer lost its records (-DJD_PLANT_NO_COMEBACK=ON, in build/sim-plant-bin), runs state-loss seeds, and requires that a
# run fails with check=no-comeback (its own message, not no-stale-put). Prints
#   plant no-comeback: FAILED AS IT MUST (<message>) [seed S]
# or "plant no-comeback: NOT CAUGHT (...)" and exits 1.
#
# Usage: tools/sim_comeback_plant.sh [--seeds N] [--first N] [--steps N] [--jobs N] [--timeout SECONDS]
#   --seeds  how many seeds are tried at most (default 200; each seed runs plain, encrypted and restore-heavy: 600 runs)
root=$(cd "$(dirname "$0")/.." && pwd)
seeds=200; first=1; steps=2000; jobs=8; limit=1200
while [ $# -gt 0 ]; do
    case "$1" in
        --seeds) seeds=$2; shift 2 ;;
        --first) first=$2; shift 2 ;;
        --steps) steps=$2; shift 2 ;;
        --jobs) jobs=$2; shift 2 ;;
        --timeout) limit=$2; shift 2 ;;
        *) echo "unknown option $1"; exit 2 ;;
    esac
done
bin="$root/build/sim-plant-bin"
out="$root/build/sim/comeback-plant"
mkdir -p "$bin" "$out" || exit 1
launcher=""
if command -v ccache >/dev/null 2>&1; then launcher="-DCMAKE_CXX_COMPILER_LAUNCHER=ccache"; fi
cap=""
if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=16G"; fi
if [ ! -f "$bin/build.ninja" ]; then
    cmake -S "$root" -B "$bin" -G Ninja -DCMAKE_BUILD_TYPE=Release -DJD_PLANT_NO_COMEBACK=ON -DJD_BUILD_APP=OFF $launcher >"$bin/configure.log" 2>&1 ||
        { tail -n 20 "$bin/configure.log"; echo "sim_comeback_plant: CONFIGURE FAILED"; exit 1; }
fi
$cap ninja -C "$bin" -j8 drivesim >"$bin/build.log" 2>&1 || { tail -n 20 "$bin/build.log"; echo "sim_comeback_plant: BUILD FAILED"; exit 1; }

if [ "$1" = "--run-one" ]; then exit 0; fi
rm -f "$out"/*.log
runone() {
    s=$1
    case $2 in 0) kind="--plain" ;; 1) kind="--encrypted" ;; *) kind="--plain --restore-heavy" ;; esac
    cap4=""
    if command -v systemd-run >/dev/null 2>&1; then cap4="systemd-run --user --scope -q -p MemoryMax=4G"; fi
    $cap4 timeout -k 10 "$limit" "$bin/drivesim" --seed "$s" --steps "$steps" --devices $((2 + s % 4)) $kind --state-loss \
        --dir "$out/$s-$2.dir" 2>&1 | tail -c 100000 >"$out/$s-$2.log"
    rm -rf "$out/$s-$2.dir"
}
export bin out steps limit
s=$first
last=$((first + seeds - 1))
running=0
while [ "$s" -le "$last" ]; do
    for k in 0 1 2; do
        runone "$s" "$k" &
        running=$((running + 1))
        if [ "$running" -ge "$jobs" ]; then wait; running=0; fi
    done
    s=$((s + 1))
done
wait
caught=$(grep -l "check=no-comeback" "$out"/*.log 2>/dev/null | head -n 1)
if [ -n "$caught" ]; then
    seed=$(basename "$caught" .log)
    msg=$(grep -m1 "no-comeback:" "$caught" | cut -c1-300)
    echo "plant no-comeback: FAILED AS IT MUST ($msg) [seed $seed]"
    exit 0
fi
other=$(grep -l "check=" "$out"/*.log 2>/dev/null | head -n 1)
echo "plant no-comeback: NOT CAUGHT (no run failed in check no-comeback among $seeds seeds x 3 kinds; first other failure: ${other:-none})"
exit 1
