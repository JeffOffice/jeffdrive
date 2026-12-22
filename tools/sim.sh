#!/bin/sh
# The million-step test: builds drivesim if needed, then runs many seeds of
# the random simulation in parallel (at most 8 at once). One line is printed
# for each failed seed, then "N seeds, M failed, T steps, S seconds". Exits
# non-zero if any seed failed or timed out, or if the build failed.
#
# Usage: tools/sim.sh [--seeds N] [--steps N] [--first N] [--jobs N]
#                     [--timeout SECONDS] [--no-kind-swaps] [--encrypted | --plain] [--restore-heavy] [--folder-choice] [--retention [--pretend-delete [--no-writer-stub]]] [--state-loss]
#                     [--no-fault NAME]... | --replay-check [--steps N] [--first N]
#   --seeds    how many seeds (default 200)
#   --steps    steps per seed (default 5000; 200 x 5000 = 1,000,000)
#   --first    the first seed (default 1); seed k uses 2 + (k mod 4) computers
#   --jobs     processes at once (default 8, at most 8)
#   --timeout  seconds one seed may take (default 1200; 3600 with --restore-heavy)
#   --encrypted / --plain  force every seed to one kind (default: the seed decides, about half each)
#   --restore-heavy  the restore step is about 30 times as frequent (a dedicated run; the default mix is unchanged)
#   --folder-choice  every second computer (the 2nd, 4th) may choose folders (online-only files): it is asked the setup question first, and some steps set its
#              policy, damage the policy file, or start its program again with the option off. Checks: settings (pin, policy), off-is-today. Without it every computer is off.
#   --retention  the retention-cleanup model (docs: tests/sim/sim.h Options::retention): the service's clock and the computers' clocks, jumps of days, a policy that changes, a
#              cleaner step that calls plan() and records what it would remove, and the check no-lost-piece at every settle
#   --pretend-delete  (with --retention) runs the engine's REAL cleaner and trash sweep (engine/cleaner.h) on the simulated bucket, with its intents, waits, trash copies and removals,
#                     and judges every removal under packs/ and trash/ with no-lost-piece. The name is old and stays: the cleaner is no longer a pretend one. The run set FAILS if no pack was removed over the whole set (half of the seeds run free of the faults that make plan() refuse the drive)
#   --no-writer-stub  (with --pretend-delete) leave out the stand-in for the writer's half (slice D): after a removal the computers' pack indexes are no longer cleared, so a put
#              that reuses a piece of a removed pack loses it, and no-lost-piece finds that (expected to fail until D is built)
#   --state-loss  the fault step state-loss (a computer loses its snapshot and state, its files stay) and a computer with no executable flag; the promise no-comeback judges them (off by default: the default mix draws nothing for it)
#   --no-fault NAME  leave a fault kind out (unknown, listing, quiet-edit, rot, junk, cache-rot, checkpoint-rot, roster, leave-out
#              (the changes of a computer's Leave Out list, in the default mix at about 6 steps in 1000), and on
#              encrypted drives moved, plain-plant, flip); may be given several times
#   --replay-check  runs 4 seeds (first, first+1, ...; the first and third forced encrypted, the
#              others plain; 2000 steps unless --steps) twice in a row and compares the two summary
#              lines, which include a hash of every step and of every byte of the bucket. Prints
#              "replay: N of 4 seeds identical" and exits non-zero if any differ (the two lines
#              are shown). Passing runs replay exactly; see docs of the sim for what could differ.
#   --no-kind-swaps  leave out the swaps of a folder and a file of the same name
#              (they are on by default; see sim.h)
# A seed's folders are under build/sim/<seed> and are removed when it passes;
# the output of a failed seed stays in build/sim/<seed>.log. To replay one:
#   build/sim-bin/drivesim --seed N --steps S --devices D --trace
# (the summary line of a failed seed names its computers and steps).
# The simulation turns off the real fsync calls (a test switch in
# engine/platform.h): it models a power cut by destroying the program at
# chosen points, never by losing unflushed writes, and the flushes only cost time.
root=$(cd "$(dirname "$0")/.." && pwd)
seeds=200; steps=5000; first=1; jobs=8; limit=1200; limitgiven=""; swaps=""; crypt=""; nofault=""; replay=""; stepsgiven=""; fchoice=""

if [ "$1" = "--run-one" ]; then
    # internal: one seed. Environment: JD_SIM_STEPS, JD_SIM_LIMIT, JD_SIM_SWAPS.
    seed=$2
    out="$root/build/sim"
    dev=$((2 + seed % 4))
    cap=""
    if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=4G"; fi
    rm -rf "$out/$seed" "$out/$seed.code"
    # The exit code of the program itself, not of the pipe: it goes through a file.
    {
        $cap timeout -k 10 "$JD_SIM_LIMIT" "$root/build/sim-bin/drivesim" --seed "$seed" --steps "$JD_SIM_STEPS" \
            --devices "$dev" --dir "$out/$seed" $JD_SIM_SWAPS $JD_SIM_ARGS 2>&1
        echo $? >"$out/$seed.code"
    } | tail -c 100000 >"$out/$seed.log"
    code=$(cat "$out/$seed.code" 2>/dev/null)
    [ -n "$code" ] || code=1
    rm -f "$out/$seed.code"
    if [ "$code" -eq 0 ]; then
        # The Leave Out cases this seed exercised, for the totals line.
        grep -o 'R3b=[0-9]* R3c=[0-9]* R3d=[0-9]* R3e=[0-9]*' "$out/$seed.log" | tail -n 1 >"$out/$seed.r3"
        # (the retention runs) the packs the pretend cleaner removed, and how many removals were judged, for the totals line
        grep -o '[0-9]* packs pretend-removed' "$out/$seed.log" | tail -n 1 | grep -o '^[0-9]*' >"$out/$seed.del"
        grep -o '[0-9]* trash copies swept' "$out/$seed.log" | tail -n 1 | grep -o '^[0-9]*' >"$out/$seed.swept"
        grep -o 'settles and [0-9]* removals' "$out/$seed.log" | tail -n 1 | grep -o '[0-9]* removals' | grep -o '^[0-9]*' >"$out/$seed.judged"
        rm -rf "$out/$seed" "$out/$seed.log"
        echo "ok" >"$out/$seed.result"
    else
        what=$(grep -m1 '^FAILED' "$out/$seed.log")
        [ "$code" -eq 124 ] || [ "$code" -eq 137 ] && what="TIMEOUT after $JD_SIM_LIMIT s (exit $code), $dev computers"
        [ -n "$what" ] || what="exit $code with no report, $dev computers"
        echo "seed $seed: $what" >"$out/$seed.result"
    fi
    exit 0
fi

while [ $# -gt 0 ]; do
    case "$1" in
        --seeds) seeds=$2; shift 2 ;;
        --steps) steps=$2; stepsgiven=1; shift 2 ;;
        --first) first=$2; shift 2 ;;
        --jobs) jobs=$2; shift 2 ;;
        --timeout) limit=$2; limitgiven=1; shift 2 ;;
        --no-kind-swaps) kindswaps=1; shift ;;
        --encrypted) crypt="$crypt --encrypted"; shift ;;
        --plain) crypt="$crypt --plain"; shift ;;
        --restore-heavy) crypt="$crypt --restore-heavy"; heavy=1; shift ;;
        --folder-choice) fchoice="--folder-choice"; shift ;;
        --retention) crypt="$crypt --retention"; shift ;;
        --pretend-delete) crypt="$crypt --pretend-delete"; pretend=1; shift ;;
        --no-writer-stub) crypt="$crypt --no-writer-stub"; shift ;;
        --state-loss) loss=" --state-loss"; shift ;;
        --no-fault) nofault="$nofault --no-fault $2"; shift 2 ;;
        --replay-check) replay=1; shift ;;
        --kind-swaps) shift ;;
        *) echo "sim.sh: unknown option $1" >&2; exit 2 ;;
    esac
done
[ "$jobs" -gt 8 ] && jobs=8
case "$crypt" in
    *--pretend-delete*) case "$crypt" in *--retention*) ;; *) echo "sim.sh: --pretend-delete needs --retention" >&2; exit 2 ;; esac ;;
esac
[ -n "$heavy" ] && [ -z "$limitgiven" ] && limit=3600
[ -n "$kindswaps" ] && swaps="--no-kind-swaps"

start=$(date +%s)
bin="$root/build/sim-bin"
mkdir -p "$bin" "$root/build/sim" || exit 1
launcher=""
if command -v ccache >/dev/null 2>&1; then launcher="-DCMAKE_CXX_COMPILER_LAUNCHER=ccache"; fi
cap=""
if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=16G"; fi
if [ ! -f "$bin/build.ninja" ]; then
    cmake -S "$root" -B "$bin" -G Ninja -DCMAKE_BUILD_TYPE=Release $launcher >"$bin/configure.log" 2>&1 || { tail -n 20 "$bin/configure.log"; echo "sim: CONFIGURE FAILED"; exit 1; }
fi
$cap ninja -C "$bin" -j8 drivesim >"$bin/build.log" 2>&1 || { tail -n 20 "$bin/build.log"; echo "sim: BUILD FAILED"; exit 1; }

if [ -n "$replay" ]; then
    [ -n "$stepsgiven" ] || steps=2000
    same=0
    dir="$root/build/sim/replay"
    rm -rf "$dir"; mkdir -p "$dir"
    for k in 0 1 2 3; do
        seed=$((first + k))
        mode="--plain"; [ $((k % 2)) -eq 0 ] && mode="--encrypted"
        for pass in 1 2; do
            ( "$bin/drivesim" --seed "$seed" --steps "$steps" --devices $((2 + seed % 4)) $mode $nofault \
                  --dir "$dir/run-$seed-$pass" 2>&1 | tail -n 1 >"$dir/$seed.$pass.txt"; rm -rf "$dir/run-$seed-$pass" ) &
        done
    done
    wait
    for k in 0 1 2 3; do
        seed=$((first + k))
        if [ -s "$dir/$seed.1.txt" ] && cmp -s "$dir/$seed.1.txt" "$dir/$seed.2.txt"; then same=$((same + 1))
        else echo "seed $seed differs:"; cat "$dir/$seed.1.txt" "$dir/$seed.2.txt"; fi
    done
    echo "replay: $same of 4 seeds identical ($steps steps)"
    [ "$same" -eq 4 ]
    exit $?
fi
rm -f "$root"/build/sim/*.result "$root"/build/sim/*.r3 "$root"/build/sim/*.del "$root"/build/sim/*.judged "$root"/build/sim/*.swept
export JD_SIM_ARGS="$crypt$loss $nofault $fchoice"
export JD_SIM_STEPS="$steps" JD_SIM_LIMIT="$limit" JD_SIM_SWAPS="$swaps"
seq "$first" $((first + seeds - 1)) | xargs -P "$jobs" -I{} sh "$0" --run-one {}

failed=0
for f in "$root"/build/sim/*.result; do
    [ -f "$f" ] || continue
    if [ "$(cat "$f")" != "ok" ]; then cat "$f"; failed=$((failed + 1)); fi
done
done_count=$(ls "$root"/build/sim/*.result 2>/dev/null | wc -l)
secs=$(( $(date +%s) - start ))
r3=$(cat "$root"/build/sim/*.r3 2>/dev/null | sed 's/R3[bcde]=//g' | awk '{b+=$1; c+=$2; d+=$3; e+=$4; n++} END {if (n) printf "Leave Out cases exercised: R3b=%d R3c=%d R3d=%d R3e=%d over %d seeds\n", b, c, d, e, n}')
removed=$(cat "$root"/build/sim/*.del 2>/dev/null | awk '{n+=$1} END {print n+0}')
judged=$(cat "$root"/build/sim/*.judged 2>/dev/null | awk '{n+=$1} END {print n+0}')
swept=$(cat "$root"/build/sim/*.swept 2>/dev/null | awk '{n+=$1} END {print n+0}')
rm -f "$root"/build/sim/*.result "$root"/build/sim/*.r3 "$root"/build/sim/*.del "$root"/build/sim/*.judged "$root"/build/sim/*.swept
if [ "$done_count" -lt "$seeds" ]; then
    echo "sim: only $done_count of $seeds seeds reported"
    failed=$((failed + seeds - done_count))
fi
[ -z "$r3" ] || echo "$r3"
if [ -n "$pretend" ]; then
    echo "pretend-delete: $removed packs removed and $swept trash copies swept over the set ($judged removals judged by no-lost-piece)"
    # F2 3: a gate that deletes nothing proves nothing.
    if [ "$failed" -eq 0 ] && [ "$removed" -eq 0 ]; then
        echo "sim: GATE FAILED: --pretend-delete removed 0 packs over the set, so no-lost-piece judged no removal"
        failed=1
    fi
fi
echo "$seeds seeds, $failed failed, $((seeds * steps)) steps, $secs seconds"
[ "$failed" -eq 0 ]
