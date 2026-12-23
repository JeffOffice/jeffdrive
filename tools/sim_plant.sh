#!/bin/sh
# The planted-bug run: proves the simulator checks still fail when they must (the old ones, and off-is-today, settings, and the online-only arms of check 18 and off-means-off, which are new; the plants of those run with --folder-choice, which drivesim turns on for them). For each old check, one run of
# drivesim with --plant <check> makes ONE disk or bucket edit (see Options::plant in tests/sim/sim.h) and the run must
# fail with that check's own name and message. A check that does not fail, or a run that fails in another check, is
# a plant that was not caught. A plant that finds nothing to edit on a seed (drivesim prints "plant <check>: no target (why)",
# for example a restore that never reaches its comparison, or a final check that does not run the named check because a file
# of the drive needs a piece that is lost for good) is not a failure of the check: the script says so and tries the next seed,
# up to 10 seeds, and the restore plant also tries --restore-heavy on each. A plant that applied and was not caught is never
# retried. One line per NO TARGET try, then one line per check:
#   plant <check>: NO TARGET on seed S (<why>)
#   plant <check>: FAILED AS IT MUST (<the check's message>) [seed S]
#   plant <check>: NOT CAUGHT (<failed in <other check>: <message> | the plant applied and the run passed | not reached ...>) [seed S]
#   plant <check>: NO TARGET on any of seeds S..S+9
# (no-lost-piece-head, no-lost-piece-version and no-lost-piece-jump (a wrong removal, then the service's clock jumps 3 years: only a judgement at the removal sees it) run with the retention mode, which a plant of theirs turns on; the third plant of that check, no-lost-piece-plan, is not
# a fault and must PASS, so it is not here: tools/sim_plan_delete.sh)
# then "sim_plant: OK" or "sim_plant: FAILED"; exits 1 unless every plant applied on some seed and was caught by its own check.
#
# Usage: tools/sim_plant.sh [--seed N] [--steps N] [--jobs N] [--timeout SECONDS] [--plain] [--tries N]
#   --seed     the first seed every plant runs on (default 10; it runs encrypted, so the secrecy plant applies; a seed on which the checks themselves fail first cannot show a plant: the new no-stale-put check fails on most encrypted seeds, 10 is one it passes)
#   --tries    how many seeds a plant that has no target is tried on (default 10)
#   --steps    steps per run (default 2000; the plants are made at the final check, the restore plant at the first restore step that is checked)
#   --jobs     runs at once (default 8, at most 8)
#   --timeout  seconds one run may take (default 1200)
#   --plain    run on unencrypted drives; the secrecy plant (a drive that keeps names secret) is then left out and reported SKIPPED
# Memory and time caps are those of tools/sim.sh (4G per run, 16G for the build, timeout -k 10).
root=$(cd "$(dirname "$0")/.." && pwd)
seed=10; steps=2000; jobs=8; limit=1200; mode="--encrypted"; tries=10
plants="vanish journal same state history pieces temp quiet join secrecy restore restore-shadow restore-hold no-lost-delete no-stale-put off-is-today settings settings-order settings-policy-lost settings-policy-silent settings-rule same-online state-online state-online-list join-online quiet-online temp-online off-means-off off-fetch records-lost records-lost-back no-lost-piece-head no-lost-piece-version hydrate-all hydrate-all-missing no-lost-piece-jump rename-followed rename-no-false-pair"

if [ "$1" = "--run-one" ]; then
    # internal: one plant, tried on seed, seed+1, ... until it applies. Arguments: check seed steps limit mode tries
    # Writes $out/<check>.log (the last run), <check>.seed (the seed and mode of that run), <check>.notes (a line per run
    # where the plant had no target).
    check=$2; first=$3; steps=$4; limit=$5; mode=$6; tries=$7
    # restore-shadow needs a restore to a moment whose state holds a copy name made by the shadow rule: seed 29201 (plain, 3 computers) has one
    [ "$check" = "restore-shadow" ] && { first=29201; mode="--plain"; }
    # restore-hold needs a restore killed while it removes the folder's only file: seed 29822 (encrypted, restore-heavy, 4 computers) has one
    [ "$check" = "restore-hold" ] && { first=29822; mode="--encrypted"; }
    # the hydrate plants need a hydrate step that reaches its comparison before any other check fails: seed 11 (encrypted, 5 computers); on seed 10 the plant's flipped file was published first
    case "$check" in hydrate-all|hydrate-all-missing) first=11 ;; esac
    out0=$3
    out="$root/build/sim/plant-$out0"
    cap=""
    if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=4G"; fi
    rm -f "$out/$check.notes"
    t=0
    while [ "$t" -lt "$tries" ]; do
        s=$((first + t))
        t=$((t + 1))
        for extra in "" "--restore-heavy"; do
            # the restore plant also tries the same seed with the restore step made about 30 times as frequent
            [ -n "$extra" ] && [ "$check" != "restore" ] && [ "$check" != "restore-shadow" ] && [ "$check" != "restore-hold" ] && continue
            rm -rf "$out/$check.dir"
            $cap timeout -k 10 "$limit" "$root/build/sim-bin/drivesim" --seed "$s" --steps "$steps" --devices $((2 + s % 4)) \
                $mode $extra --plant "$check" --dir "$out/$check.dir" 2>&1 | tail -c 100000 >"$out/$check.log"
            rm -rf "$out/$check.dir"
            echo "$s $extra" >"$out/$check.seed"
            why=$(sed -n "s/^plant $check: no target (\(.*\))\$/\1/p" "$out/$check.log" | head -n 1)
            [ -z "$why" ] && break 2
            echo "plant $check: NO TARGET on seed $s${extra:+ ($extra)} ($why)" >>"$out/$check.notes"
        done
    done
    exit 0
fi

while [ $# -gt 0 ]; do
    case "$1" in
        --seed) seed=$2; shift 2 ;;
        --steps) steps=$2; shift 2 ;;
        --jobs) jobs=$2; shift 2 ;;
        --timeout) limit=$2; shift 2 ;;
        --plain) mode="--plain"; shift ;;
        --tries) tries=$2; shift 2 ;;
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
rm -f "$out"/*.log "$out"/*.notes "$out"/*.seed
run="$plants"
[ "$mode" = "--plain" ] && run=$(echo "$plants" | sed 's/secrecy//')
echo $run | tr ' ' '\n' | xargs -P "$jobs" -I{} sh "$0" --run-one {} "$seed" "$steps" "$limit" "$mode" "$tries"

failed=0
for c in $plants; do
    log="$out/$c.log"
    if [ "$c" = secrecy ] && [ "$mode" = "--plain" ]; then
        echo "plant secrecy: SKIPPED (a plain drive keeps no names secret; run without --plain)"
        continue
    fi
    [ -f "$out/$c.notes" ] && cat "$out/$c.notes"
    used=$(cat "$out/$c.seed" 2>/dev/null)
    at=" [seed ${used:-?}]"
    note=$(sed -n "s/^plant $c: \(.*\)\$/\1/p" "$log" 2>/dev/null | head -n 1)
    head=$(grep -m1 '^FAILED' "$log" 2>/dev/null)
    got=$(echo "$head" | sed -n 's/.* check=\([^ ]*\).*/\1/p')
    # the parts of check 17 all fail in check "settings", each with its own words
    want=$c; needle=""
    [ "$c" = restore-shadow ] && want=restore
    [ "$c" = restore-hold ] && want=restore
    case "$c" in
        settings-order) want=settings; needle="policy-lost-safe" ;;
        settings-policy-lost) want=settings; needle="says it has lost its policy" ;;
        settings-policy-silent) want=settings; needle="does not say so" ;;
        settings-rule) want=settings; needle="works by another rule" ;;
        settings) needle="pin-one-way" ;;
        rename-followed) needle="is not the rules the rename gives" ;;
        rename-no-false-pair) needle="no rename of another computer explains" ;;
        state-online-list) want=state-online; needle="onlineList" ;;
        records-lost) want=records-lost-or-rewound; needle="journaled a Delete of it" ;;
        records-lost-back) want=records-lost-or-rewound; needle="is on its disk again" ;;
        hydrate-all-missing) want=hydrate-all; needle="no file of that name" ;;
        hydrate-all) needle="bytes that are not the drive" ;;
        off-fetch) want=off-means-off; needle="belongs only to files of folders it keeps off" ;;
        no-lost-piece-head) want=no-lost-piece; needle="is named by a head of that path" ;;
        no-lost-piece-version) want=no-lost-piece; needle="named by a version still in retention" ;;
        no-lost-piece-jump) want=no-lost-piece; needle="named by a version still in retention" ;;
    esac
    msg=$(grep -A1 -m1 '^FAILED' "$log" 2>/dev/null | sed -n 2p | sed 's/^ *//' | cut -c1-200)
    case "$note" in
        applied)
            if [ "$got" = "$want" ] && [ -n "$needle" ] && ! grep -A1 -m1 '^FAILED' "$log" | grep -q "$needle"; then
                echo "plant $c: NOT CAUGHT (applied; failed in $got, but not with \"$needle\": $msg)$at"; failed=$((failed + 1))
            elif [ "$got" = "$want" ]; then
                echo "plant $c: FAILED AS IT MUST ($msg)$at"
            elif [ -n "$got" ]; then
                echo "plant $c: NOT CAUGHT (applied; failed in $got: $msg)$at"; failed=$((failed + 1))
            else
                echo "plant $c: NOT CAUGHT (applied; the run passed)$at"; failed=$((failed + 1))
            fi ;;
        "no target"*)
            echo "plant $c: NO TARGET on any of $tries seeds from $seed"; failed=$((failed + 1)) ;;
        "")
            echo "plant $c: NOT CAUGHT (no result: the run was cut off or crashed)$at"; failed=$((failed + 1)) ;;
        *)
            echo "plant $c: NOT CAUGHT ($note${msg:+; $got: $msg})$at"; failed=$((failed + 1)) ;;
    esac
done
if [ "$failed" -eq 0 ]; then
    rm -rf "$out"
    echo "sim_plant: OK"
else
    echo "sim_plant: FAILED"
    exit 1
fi
