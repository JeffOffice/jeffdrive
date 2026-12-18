#!/bin/sh
# Proves the simulator behaves exactly as before: runs seeds 1-200 at 2,000 steps in three modes
# (plain, encrypted, restore-heavy) and keeps one line per (mode, seed): the hash of the final
# bucket and every computer's folder (drivesim --print-hash) and the summary line.
#
# Usage: tools/sim_baseline.sh record FILE    write the lines to FILE
#        tools/sim_baseline.sh compare FILE   run again; print only the lines that differ; exit 1 if any
# JD_BL_EXTRA="--no-stamp" adds that option to every drivesim run (a branch with the stamp object, compared with a build without it).
# Same limits as tools/sim.sh: 8 seeds at once, 4G of memory each, 1200 s per seed (3600 s restore-heavy),
# computers = 2 + seed mod 4. Restore-heavy seeds are slow; the whole run takes tens of minutes.
root=$(cd "$(dirname "$0")/.." && pwd)
seeds=200; steps=2000

if [ "$1" = "--run-one" ]; then
    # internal: --run-one MODE SEED (environment: JD_BL_STEPS, JD_BL_OUT)
    mode=$2; seed=$3; out=$JD_BL_OUT; steps=$JD_BL_STEPS
    limit=1200; flag="--$mode"
    [ "$mode" = "restore-heavy" ] && limit=3600
    cap=""
    if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=4G"; fi
    dir="$root/build/sim-baseline/run-$mode-$seed"
    rm -rf "$dir"
    $cap timeout -k 10 "$limit" "$root/build/sim-bin/drivesim" --seed "$seed" --steps "$steps" \
        --devices $((2 + seed % 4)) --dir "$dir" $flag $JD_BL_EXTRA --print-hash >"$out/$mode-$seed.raw" 2>&1
    code=$?
    sum=$(grep -m1 '^seed [0-9]*' "$out/$mode-$seed.raw" | tail -n 1)
    st=$(grep '^state ' "$out/$mode-$seed.raw" | tail -n 1)
    [ -n "$sum" ] || sum="no summary (exit $code)"
    [ -n "$st" ] || st="state none"
    echo "$mode $seed $st | $sum" >"$out/$mode-$seed.line"
    rm -rf "$dir" "$out/$mode-$seed.raw"
    exit 0
fi

action=$1; file=$2
case "$action" in record | compare) ;; *) echo "usage: sim_baseline.sh record|compare FILE" >&2; exit 2 ;; esac
[ -n "$file" ] || { echo "usage: sim_baseline.sh record|compare FILE" >&2; exit 2; }
steps=${JD_BASELINE_STEPS:-$steps}; seeds=${JD_BASELINE_SEEDS:-$seeds}
export steps

bin="$root/build/sim-bin"
mkdir -p "$bin" "$root/build/sim-baseline" || exit 1
launcher=""
if command -v ccache >/dev/null 2>&1; then launcher="-DCMAKE_CXX_COMPILER_LAUNCHER=ccache"; fi
cap=""
if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=16G"; fi
if [ ! -f "$bin/build.ninja" ]; then
    cmake -S "$root" -B "$bin" -G Ninja -DCMAKE_BUILD_TYPE=Release $launcher >"$bin/configure.log" 2>&1 || { tail -n 20 "$bin/configure.log"; echo "sim_baseline: CONFIGURE FAILED"; exit 1; }
fi
$cap ninja -C "$bin" -j8 drivesim >"$bin/build.log" 2>&1 || { tail -n 20 "$bin/build.log"; echo "sim_baseline: BUILD FAILED"; exit 1; }

out=$(mktemp -d "$root/build/sim-baseline/out.XXXXXX") || exit 1
start=$(date +%s)
export JD_BL_STEPS="$steps" JD_BL_OUT="$out" JD_BL_EXTRA="${JD_BL_EXTRA:-}"
# restore-heavy first: the slowest seeds start early
for mode in restore-heavy encrypted plain; do
    seq 1 "$seeds" | while read -r k; do echo "$mode $k"; done
done | xargs -P 8 -L 1 sh "$0" --run-one

: >"$out/all"
for mode in plain encrypted restore-heavy; do
    seq 1 "$seeds" | while read -r k; do cat "$out/$mode-$k.line" 2>/dev/null || echo "$mode $k missing"; done >>"$out/all"
done
secs=$(( $(date +%s) - start ))
if [ "$action" = record ]; then
    cp "$out/all" "$file"
    echo "recorded $(wc -l <"$file") lines to $file in $secs seconds"
    rm -rf "$out"
    exit 0
fi
if diff "$file" "$out/all" >"$out/diff"; then
    echo "compare: no differences ($(wc -l <"$file") lines, $secs seconds)"
    rm -rf "$out"
    exit 0
fi
grep '^[<>]' "$out/diff"
echo "compare: $(grep -c '^<' "$out/diff") lines differ ($secs seconds)"
rm -rf "$out"
exit 1
