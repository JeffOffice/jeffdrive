#!/bin/sh
# Plant (c) of no-lost-piece (not a fault: a question put to plan()). On the quiet drive of each seed's final check the cleaner of a computer with a
# right clock is run, the service's clock is moved to the first moment at which plan() chooses a pack, and the packs it chose are removed from the
# bucket (after the wait when the plan after it still holds them, else at once). The check no-lost-piece must then pass. Prints one line per seed:
#   seed S: PASSED (plan() chose ... removed ...)    the check held: what plan() chose was safe on that drive
#   seed S: FAILED (<the check's message>)           a counterexample: plan() chose a pack that holds a piece something still needs
#   seed S: no target (<why>)                        plan() never chose a pack on that drive (refused, or nothing to take)
# and a totals line. Exits 1 if any seed FAILED.
# Usage: tools/sim_plan_delete.sh [--seeds N] [--first N] [--steps N] [--jobs N] [--plain | --encrypted] [--quiet-faults]
#   --quiet-faults  the faults that leave a damaged or planted object in the bucket for good (junk, moved, plain-plant, flip, roster, checkpoint-rot,
#                   cache-rot, rot) are left out, so that plan() is not refused for them
root=$(cd "$(dirname "$0")/.." && pwd)
seeds=24; first=1; steps=2000; jobs=8; mode=""; quiet=""
if [ "$1" = "--run-one" ]; then
    s=$2; out="$root/build/sim/plandel"
    cap=""; command -v systemd-run >/dev/null 2>&1 && cap="systemd-run --user --scope -q -p MemoryMax=4G"
    $cap timeout -k 10 1200 "$root/build/sim-bin/drivesim" --seed "$s" --steps "$JD_PD_STEPS" --devices $((2 + s % 4)) $JD_PD_ARGS --plant no-lost-piece-plan --dir "$out/$s.dir" 2>&1 | tail -c 20000 >"$out/$s.log"
    rm -rf "$out/$s.dir"
    exit 0
fi
while [ $# -gt 0 ]; do
    case "$1" in
        --seeds) seeds=$2; shift 2 ;;
        --first) first=$2; shift 2 ;;
        --steps) steps=$2; shift 2 ;;
        --jobs) jobs=$2; shift 2 ;;
        --plain) mode="--plain"; shift ;;
        --encrypted) mode="--encrypted"; shift ;;
        --quiet-faults) quiet="--no-fault junk --no-fault moved --no-fault plain-plant --no-fault flip --no-fault roster --no-fault checkpoint-rot --no-fault cache-rot --no-fault rot"; shift ;;
        *) echo "sim_plan_delete.sh: unknown option $1" >&2; exit 2 ;;
    esac
done
[ "$jobs" -gt 8 ] && jobs=8
bin="$root/build/sim-bin"; out="$root/build/sim/plandel"
mkdir -p "$bin" "$out" || exit 1
rm -f "$out"/*.log
cap=""; command -v systemd-run >/dev/null 2>&1 && cap="systemd-run --user --scope -q -p MemoryMax=16G"
if [ ! -f "$bin/build.ninja" ]; then
    cmake -S "$root" -B "$bin" -G Ninja -DCMAKE_BUILD_TYPE=Release >"$bin/configure.log" 2>&1 || { echo "sim_plan_delete: CONFIGURE FAILED"; exit 1; }
fi
$cap ninja -C "$bin" -j8 drivesim >"$bin/build.log" 2>&1 || { tail -n 20 "$bin/build.log"; echo "sim_plan_delete: BUILD FAILED"; exit 1; }
export JD_PD_STEPS="$steps" JD_PD_ARGS="$mode $quiet"
seq "$first" $((first + seeds - 1)) | xargs -P "$jobs" -I{} sh "$0" --run-one {}
passed=0; failed=0; none=0
for s in $(seq "$first" $((first + seeds - 1))); do
    log="$out/$s.log"
    note=$(sed -n 's/^plant no-lost-piece-plan: \(.*\)$/\1/p' "$log" | head -n 1)
    if grep -q '^FAILED' "$log"; then
        echo "seed $s: FAILED ($(grep -m1 -A1 '^FAILED' "$log" | tr '\n' ' ' | cut -c1-400))"; failed=$((failed + 1))
    elif [ "$note" = applied ]; then
        echo "seed $s: PASSED"; passed=$((passed + 1))
    else
        echo "seed $s: ${note:-no result}"; none=$((none + 1))
    fi
done
echo "plan-delete: $passed passed, $failed failed, $none no target, of $seeds seeds"
[ "$failed" -eq 0 ]
