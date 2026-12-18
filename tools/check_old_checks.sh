#!/bin/sh
# The old-check text guard (online-only design, section 13, "S1's extra obligations", R7-7 (ii)). The simulator's
# S0 hash and summary prove the engine's results are unchanged; they cannot see a weakened old check. So the bodies
# of the old checks must not be edited at all: new code goes in lines ABOVE a body's first line (an early return or
# continue), never inside or around it.
#
# For each old check function below, this compares tests/sim/sim.cpp with the same file at commit 2f1be62 (the
# last commit before any online-only work; read with git, so there is nothing to keep in step). Its signature must
# be unchanged, and its body (the lines after the signature up to the closing brace) must END with the old body, line
# for line: lines added above the old first line are allowed; a line changed or removed inside, or added below the
# old first line, fails. Read-only. Usage: tools/check_old_checks.sh [--file PATH]   (PATH: another copy of sim.cpp)
# Prints "check_old_checks: OK" or one line per changed function and "check_old_checks: FAILED"; exits 1 on failure.
root=$(cd "$(dirname "$0")/.." && pwd)
base=2f1be62
cur="$root/tests/sim/sim.cpp"
[ "$1" = "--file" ] && cur=$2

# name:signature-start (the text each function's first line begins with)
funcs='settle:    void settle(
checkVanish:    void checkVanish(
samePair:    void samePair(
checkSame:    void checkSame(
checkState:    void checkState(
checkHistory:    void checkHistory(
checkPieces:    void checkPieces(
checkTemp:    void checkTemp(
checkQuiet:    void checkQuiet(
checkJoin:    void checkJoin(
checkSecrecy:    void checkSecrecy(
restoreStep:    void restoreStep(
vanishReason:int vanishReason('

tmp=$(mktemp -d "${TMPDIR:-/tmp}/oldchecks.XXXXXX") || exit 2
trap 'rm -rf "$tmp"' EXIT
git -C "$root" show "$base:tests/sim/sim.cpp" >"$tmp/ref.cpp" 2>"$tmp/err" || { cat "$tmp/err"; echo "check_old_checks: cannot read tests/sim/sim.cpp at $base"; exit 2; }
[ -f "$cur" ] || { echo "check_old_checks: no file $cur"; exit 2; }

# part FILE PREFIX sig|body: the signature lines, or the body lines, of the function that starts with PREFIX.
part() {
    awk -v pre="$2" -v want="$3" '
        st == 0 && index($0, pre) == 1 { st = 1; match($0, /^ */); ind = substr($0, 1, RLENGTH) }
        st == 1 { if (want == "sig") print; if ($0 ~ /\{$/) st = 2; next }
        st == 2 { if ($0 == ind "}") { st = 3; exit } if (want == "body") print }
        END { if (st != 3) exit 3 }' "$1"
}

echo "$funcs" | while IFS= read -r line; do
    name=${line%%:*}; pre=${line#*:}
    printf '%s\n' "$pre" >"$tmp/pre"
    part "$tmp/ref.cpp" "$pre" sig >"$tmp/rs" || { echo "old check $name: not found at $base"; echo x >>"$tmp/bad"; continue; }
    part "$tmp/ref.cpp" "$pre" body >"$tmp/rb"
    if ! part "$cur" "$pre" sig >"$tmp/cs" || ! part "$cur" "$pre" body >"$tmp/cb"; then
        echo "old check $name: is gone or its closing brace moved"; echo x >>"$tmp/bad"; continue
    fi
    n=$(wc -l <"$tmp/rb")
    tail -n "$n" "$tmp/cb" >"$tmp/ct"
    if ! cmp -s "$tmp/rs" "$tmp/cs" || ! cmp -s "$tmp/rb" "$tmp/ct"; then
        echo "old check $name: its signature or a line of its body was changed, removed, or added inside it (lines may only be added above its first body line)"
        echo x >>"$tmp/bad"
    fi
done
# The twin guard: restoreStepShadow (the restore step for a moment whose state holds a copy name the shadow rule made) is a copy of
# restoreStep, and most restore steps run through it. Its body must equal restoreStep's body in the file being checked, line for
# line, except the lines between "// shadow-exemption begin" and "// shadow-exemption end" (markers included), at most 12 lines.
part "$cur" "    void restoreStep(" body >"$tmp/twa" || { echo "twin guard: restoreStep not found"; echo x >>"$tmp/bad"; }
part "$cur" "    void restoreStepShadow(" body >"$tmp/twb" || { echo "twin guard: restoreStepShadow not found"; echo x >>"$tmp/bad"; }
awk '/\/\/ shadow-exemption begin$/ { if (inx) bad = 1; inx = 1; n++; next }
     /\/\/ shadow-exemption end$/ { if (!inx) bad = 1; inx = 0; n++; next }
     inx { n++; next }
     { print }
     END { if (inx || bad || n > 12) print "twin guard: exemption markers are unbalanced or cover more than 12 lines" > "/dev/stderr" }' "$tmp/twb" >"$tmp/twc" 2>"$tmp/twerr"
if [ -s "$tmp/twerr" ]; then cat "$tmp/twerr"; echo x >>"$tmp/bad"; fi
if ! cmp -s "$tmp/twa" "$tmp/twc"; then
    echo "twin guard: restoreStepShadow differs from restoreStep outside the shadow-exemption blocks:"
    diff "$tmp/twa" "$tmp/twc" | head -n 6
    echo x >>"$tmp/bad"
fi
if [ -s "$tmp/bad" ]; then
    echo "check_old_checks: FAILED"
    exit 1
fi
echo "check_old_checks: OK"
