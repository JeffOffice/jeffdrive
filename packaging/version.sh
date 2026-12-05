#!/bin/sh
# Prints JeffDrive's version, read from the top-level project() line of CMakeLists.txt (the one source; the app gets JD_VERSION from it).
# Usage: packaging/version.sh
here=$(cd "$(dirname "$0")" && pwd)
ver=$(sed -n 's/^project(JeffDrive VERSION \([0-9][0-9.]*\).*/\1/p' "$here/../CMakeLists.txt")
[ -n "$ver" ] || { echo "version.sh: no project(JeffDrive VERSION ...) in CMakeLists.txt" >&2; exit 1; }
echo "$ver"
