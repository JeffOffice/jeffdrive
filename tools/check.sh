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

# The simulator's old checks may not be weakened (tools/check_old_checks.sh). It reads git history, so an export
# without .git skips it and says so.
if git -C "$root" rev-parse --git-dir >/dev/null 2>&1; then
    if ! sh "$root/tools/check_old_checks.sh"; then
        echo "check: OLD CHECKS CHANGED after $(( $(date +%s) - start )) s"
        exit 1
    fi
else
    echo "check: not a git checkout, so the old-check guard was skipped"
fi
cap=""
if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=16G"; fi
launcher=""
if command -v ccache >/dev/null 2>&1; then launcher="-DCMAKE_CXX_COMPILER_LAUNCHER=ccache"; fi

# The app needs Qt 6 (JD_QT, or ~/Qt/6.8.3/gcc_64 when that exists; otherwise
# whatever cmake finds) and the JeffOffice source (JD_JEFFOFFICE_DIR, else it is
# fetched with git; see cmake/jdlook.cmake). Without Qt only the engine is built.
qt=""
if [ -n "$JD_QT" ]; then qt="-DCMAKE_PREFIX_PATH=$JD_QT"; elif [ -d "$HOME/Qt/6.8.3/gcc_64" ]; then qt="-DCMAKE_PREFIX_PATH=$HOME/Qt/6.8.3/gcc_64"; fi
jo=""
if [ -n "$JD_JEFFOFFICE_DIR" ]; then jo="-DJD_JEFFOFFICE_DIR=$JD_JEFFOFFICE_DIR"; fi

cmake -S "$root" -B "$dir/b" -G Ninja -DCMAKE_BUILD_TYPE=Release $launcher $qt $jo >"$dir/build.log" 2>&1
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
    # The limit catches a hung test. --slow passed in 1200-1500 s on a quiet machine, too close to
    # 1800 s on a busy one (three false failures on Dec 17), so it gets an hour.
    limit=1800
    case " $* " in *" --slow "*) limit=3600 ;; esac
    (cd "$dir/b" && timeout -k 10 "$limit" ./drivetests "$@" 2>&1; echo $? >"$dir/code")
} | tail -c 200000 >"$log"
code=$(cat "$dir/code" 2>/dev/null)
[ -n "$code" ] || code=1
tail -n 12 "$log"
# The app's tests, when the app was built (they run on the offscreen platform).
if [ -x "$dir/b/app/jeffdriveapptests" ]; then
    {
        # Each class has its own limit (JD_TEST_CLASS_SECONDS, 900 s); the whole run gets 1800 s. It once had 600 s, and on a busy
        # machine (Dec 17) the run was cut off in its last class with no test failed.
        (cd "$dir/b" && QT_QPA_PLATFORM=offscreen timeout -k 10 1800 ./app/jeffdriveapptests 2>&1; echo $? >"$dir/appcode")
    } | head -c 50000000 >"$dir/app.log"
    appcode=$(cat "$dir/appcode" 2>/dev/null)
    [ -n "$appcode" ] || appcode=1
    grep -E "^FAIL|^CLASS FAILED" "$dir/app.log" | tail -n 14
    # Every test class prints a "Start testing" line and a "Totals" line. A class that ran no test at all (0 passed, 0 failed)
    # is a failure unless it is one of the picture or live-server classes, which skip by design when their folder or server is not
    # given. (A skipping class once silenced every class after it, and the run still ended OK.)
    awk -v by_design=" SettingsShotTests AboutShotTests ExportShotTests ShareShotTests StatusShotTests HistoryShotTests ShotTests SetupShotTests BucketCheckLiveTests " '
        /^\*\*\*\*\*\*\*\*\* Start testing of / { cls = $5; started++ }
        /^Totals:/ {
            gsub(",", "", $0)
            p += $2; f += $4; k += $6; ended++
            if ($2 + $4 == 0 && index(by_design, " " cls " ") == 0) { print "check: the test class " cls " ran 0 tests"; bad++ }
        }
        END {
            printf "app tests: %d passed, %d failed, %d skipped in %d classes\n", p, f, k, ended
            if (started != ended) { print "check: " started " test classes began and " ended " finished"; bad++ }
            exit bad ? 1 : 0
        }' "$dir/app.log"
    emptycode=$?
    echo "app tests: exit $appcode"
    [ "$appcode" -eq 124 ] || [ "$appcode" -eq 137 ] && echo "app tests: the run was stopped at its time limit"
    [ "$appcode" -eq 0 ] || code=$appcode
    [ "$emptycode" -eq 0 ] || { [ "$code" -ne 0 ] || code=1; }
fi
secs=$(( $(date +%s) - start ))
if [ "$code" -eq 0 ]; then echo "check: OK in $secs s"; else echo "check: FAILED (exit $code) after $secs s"; fi
rm -rf "$dir/b"
[ "$code" -eq 0 ] && rm -rf "$dir"
exit "$code"
