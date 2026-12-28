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
# The five plants of the engine's real cleaner and sweep (no-lost-piece-hold, -holdorder, -settle, -copy, -sweep; -policy is unit-tested only: the 7-day intent wait covers it; Options::plant in tests/sim/sim.h) are not edits
# of the final check: each turns off ONE rule of the cleaner, and the sim (--retention --pretend-delete --no-writer-stub, which the plant turns on) must FAIL
# in ANY check with the plant on, AND PASS the same seed with the same options with the plant off, on some seed of the first $ruleruns (default 600). Seeds run $jobs at a time, a batch at a time,
# and the first failing seed ends that plant. One line each:
#   plant <name>: with the plant ON, seed S FAILED in check C after N runs (<message>)
#   plant <name>: with the plant OFF, the same seed S and options PASSED
#   plant <name>: NOT CAUGHT (<why>)
# then "sim_plant: OK" or "sim_plant: FAILED"; exits 1 unless every plant applied on some seed and was caught by its own check.
#
# Usage: tools/sim_plant.sh [--seed N] [--steps N] [--jobs N] [--timeout SECONDS] [--plain] [--tries N] [--rule-runs N] [--rule-steps N] [--rules-only] [--rule-plants "NAMES"]
#   --rule-runs   the most seeds a rule plant is tried on (default 600); --rule-steps  steps of those runs (default 3000)
#   --seed     the first seed every plant runs on (default 10; it runs encrypted, so the secrecy plant applies; a seed on which the checks themselves fail first cannot show a plant: the new no-stale-put check fails on most encrypted seeds, 10 is one it passes)
#   --tries    how many seeds a plant that has no target is tried on (default 10)
#   --steps    steps per run (default 2000; the plants are made at the final check, the restore plant at the first restore step that is checked)
#   --jobs     runs at once (default 8, at most 8)
#   --timeout  seconds one run may take (default 1200)
#   --plain    run on unencrypted drives; the secrecy plant (a drive that keeps names secret) is then left out and reported SKIPPED
# Memory and time caps are those of tools/sim.sh (4G per run, 16G for the build, timeout -k 10).
root=$(cd "$(dirname "$0")/.." && pwd)
seed=10; steps=2000; jobs=8; limit=1200; mode="--encrypted"; tries=10; ruleruns=600; rulesteps=3000
rule_plants="no-lost-piece-hold no-lost-piece-holdorder no-lost-piece-settle no-lost-piece-copy no-lost-piece-sweep"
plants="vanish journal same state history pieces temp quiet join secrecy restore restore-shadow restore-hold no-lost-delete no-stale-put off-is-today settings settings-order settings-policy-lost settings-policy-silent settings-rule same-online state-online state-online-list join-online quiet-online temp-online off-means-off off-fetch records-lost records-lost-back no-lost-piece-head no-lost-piece-version hydrate-all hydrate-all-missing no-lost-piece-jump rename-followed rename-no-false-pair own-rename-keeps move-online"

if [ "$1" = "--run-rule-one" ]; then
    # internal: one seed of a rule plant. Arguments: plant seed steps limit mode [off]. Writes build/sim/plant-rule/<plant>.<seed>.log (and .code, the exit code).
    # With "off" it is the same seed with the same options and no plant (the options the plant turns on are given by hand): <plant>.<seed>.off.log
    plant=$2; s=$3; steps=$4; limit=$5; mode=$6; what="--plant $2"; tag=""
    if [ "$7" = "off" ]; then what="--retention --pretend-delete --no-writer-stub"; tag=".off"; fi
    out="$root/build/sim/plant-rule"
    cap=""
    if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=4G"; fi
    {
        $cap timeout -k 10 "$limit" "$root/build/sim-bin/drivesim" --seed "$s" --steps "$steps" --devices $((2 + s % 4)) \
            $mode $what --dir "$out/$plant.$s$tag.dir" 2>&1
        echo $? >"$out/$plant.$s$tag.code"
    } | tail -c 100000 >"$out/$plant.$s$tag.log"
    rm -rf "$out/$plant.$s$tag.dir"
    exit 0
fi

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
    # a followed folder rename is rare (about 1 seed in 10, and which seeds move whenever a step draws another random number): that plant tries 40 seeds
    [ "$check" = "rename-followed" ] && [ "$tries" -lt 40 ] && tries=40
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
        --rule-runs) ruleruns=$2; shift 2 ;;
        --rule-steps) rulesteps=$2; shift 2 ;;
        --rules-only) plants=""; shift ;;
        --rule-plants) rule_plants=$2; plants=""; shift 2 ;;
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
        own-rename-keeps) needle="renamed a folder itself and its policy is not the rules" ;;
        move-online) needle="renamed an online-only folder on the drive and its policy is not the rules" ;;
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
            echo "plant $c: NO TARGET on any of the seeds tried from $seed"; failed=$((failed + 1)) ;;
        "")
            echo "plant $c: NOT CAUGHT (no result: the run was cut off or crashed)$at"; failed=$((failed + 1)) ;;
        *)
            echo "plant $c: NOT CAUGHT ($note${msg:+; $got: $msg})$at"; failed=$((failed + 1)) ;;
    esac
done
# The rule plants: seeds seed.. in batches of $jobs, up to $ruleruns. A seed catches the plant when the run FAILS IN ANY CHECK with the plant on AND the same seed
# with the same options PASSES with the plant off (so the rule matters there). A seed that fails with the plant off too is a failure of the engine or the sim
# without any plant: it is listed, it catches nothing, and it is NOT a pass.
rout="$root/build/sim/plant-rule"
rm -rf "$rout"; mkdir -p "$rout"
for c in $rule_plants; do
    n=0; caught=""; other=0; normal=""; s0=$seed
    # the copy plant needs a judged-dead pack whose needed piece has no other copy (packs/, the local file): after R6a the 600 seeds from 10 have none; seed 640 (4 computers) has one
    [ "$c" = "no-lost-piece-copy" ] && [ "$seed" = 10 ] && s0=640
    while [ "$n" -lt "$ruleruns" ] && [ -z "$caught" ]; do
        b=$jobs; [ $((ruleruns - n)) -lt "$b" ] && b=$((ruleruns - n))
        seq $((s0 + n)) $((s0 + n + b - 1)) | xargs -P "$jobs" -I{} sh "$0" --run-rule-one "$c" {} "$rulesteps" "$limit" "$mode"
        for k in $(seq 0 $((b - 1))); do
            sd=$((s0 + n + k))
            grep -q '^FAILED' "$rout/$c.$sd.log" 2>/dev/null || continue   # passed, or timed out: nothing to say
            sh "$0" --run-rule-one "$c" "$sd" "$rulesteps" "$limit" "$mode" off
            if [ "$(cat "$rout/$c.$sd.off.code" 2>/dev/null)" = "0" ]; then caught=$sd; used=$((n + k + 1)); break; fi
            normal="$normal $sd"
        done
        n=$((n + b))
        [ -n "$caught" ] || rm -f "$rout/$c".*
    done
    if [ -z "$caught" ]; then
        echo "plant $c: NOT CAUGHT (the $ruleruns runs from seed $s0: none failed with the plant on and passed with it off)"
        [ -n "$normal" ] && echo "plant $c: seeds that fail with NO plant too (a possible engine bug, not a catch):$normal"
        failed=$((failed + 1))
        continue
    fi
    log="$rout/$c.$caught.log"
    got=$(grep -m1 '^FAILED' "$log" | sed -n 's/.* check=\([^ ]*\).*/\1/p')
    msg=$(grep -A1 -m1 '^FAILED' "$log" | sed -n 2p | sed 's/^ *//' | cut -c1-220)
    echo "plant $c: with the plant ON, seed $caught FAILED in check $got after $used runs ($msg)"
    echo "plant $c: with the plant OFF, the same seed $caught and options PASSED"
    [ -n "$normal" ] && echo "plant $c: (seeds that failed with no plant too, before the catch:$normal)"
    rm -f "$rout/$c".*
done
if [ "$failed" -eq 0 ]; then
    rm -rf "$out" "$rout"
    echo "sim_plant: OK"
else
    echo "sim_plant: FAILED"
    exit 1
fi
