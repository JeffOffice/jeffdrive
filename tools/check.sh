#!/bin/sh
# Builds JeffDrive from nothing and runs its tests. Exits with the test
# program's own exit code; a failed build, or a missing or timed-out test
# program, is non-zero too. Pass --slow to run the slow tests as well.
# Usage: tools/check.sh [--slow]
root=$(cd "$(dirname "$0")/.." && pwd)
start=$(date +%s)
dir="$root/build/check-$$"
log="$dir/test.log"
rm -rf "$dir"
mkdir -p "$dir" || exit 1
cap=""
if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=16G"; fi
launcher=""
if command -v ccache >/dev/null 2>&1; then launcher="-DCMAKE_CXX_COMPILER_LAUNCHER=ccache"; fi

cmake -S "$root" -B "$dir/b" -G Ninja -DCMAKE_BUILD_TYPE=Release $launcher >"$dir/build.log" 2>&1
code=$?
if [ $code -eq 0 ]; then
    $cap ninja -C "$dir/b" -j8 >>"$dir/build.log" 2>&1
    code=$?
fi
if [ $code -ne 0 ]; then
    tail -n 20 "$dir/build.log"
    echo "check: BUILD FAILED (exit $code) after $(( $(date +%s) - start )) s"
    exit $code
fi
if [ ! -x "$dir/b/drivetests" ]; then
    echo "check: the test program was not built"
    exit 1
fi

# The exit code of the test program itself, not of the pipe: the shell hands
# it back through a file descriptor, because a pipe reports its last command.
{
    (cd "$dir/b" && timeout -k 10 1800 ./drivetests "$@" 2>&1; echo $? >"$dir/code")
} | tail -c 200000 >"$log"
code=$(cat "$dir/code" 2>/dev/null)
[ -n "$code" ] || code=1
tail -n 12 "$log"
secs=$(( $(date +%s) - start ))
if [ "$code" -eq 0 ]; then echo "check: OK in $secs s"; else echo "check: FAILED (exit $code) after $secs s"; fi
rm -rf "$dir/b"
[ "$code" -eq 0 ] && rm -rf "$dir"
exit "$code"
