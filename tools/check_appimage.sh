#!/bin/bash
# Checks a finished JeffDrive AppImage (packaging/linux/build-appimage.sh makes it) by unpacking it with its own --appimage-extract and
# by running it, never by installing anything:
#  - AppRun, the desktop entry (validated), and the icon are at the top;
#  - both license files byte-identical to the repository's, every manifest text, the manifest, and the Debian copyright file;
#  - nothing refers to the build machine: the program's run path is only $ORIGIN/../lib, no library or plugin has an absolute run path,
#    every Qt library the program loads is the AppImage's own, no text file names /home/ or this checkout;
#  - the AppImage STARTS, offscreen, as the .deb check does (a made-up home and XDG folders, TMPDIR, a private D-Bus session, timeout,
#    the single-instance socket, JD_QUIT_AFTER_MS ending it with status 0), by its mount when FUSE works here and by
#    --appimage-extract-and-run when not;
#  - with start at sign-in turned on through the program's own call (JD_SET_AUTOSTART=on, the one the Settings page uses), the entry it
#    wrote starts the AppImage FILE (Exec and TryExec), not a path inside the mount.
# JD_APPIMAGE_NO_FUSE=1 takes the extract-and-run way even where FUSE works.
# Prints one line, "appimage: OK ..." or "appimage: FAILED; what is wrong"; exit status 1 when wrong.
# Usage: tools/check_appimage.sh <JeffDrive-version-x86_64.AppImage>
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
img=${1:-}
[ -f "$img" ] || { echo "appimage: FAILED; usage: tools/check_appimage.sh <file.AppImage>"; exit 1; }
img=$(cd "$(dirname "$img")" && pwd -P)/$(basename "$img")
T=$(mktemp -d /tmp/jda.XXXXXX) || exit 1
trap 'rm -rf "$T"' EXIT
bad=""
note() { bad="$bad; $*"; }
ver=$("$root/packaging/version.sh") || { echo "appimage: FAILED; packaging/version.sh failed"; exit 1; }
[ "$(basename "$img")" = "JeffDrive-$ver-x86_64.AppImage" ] || note "the file is named $(basename "$img"), not JeffDrive-$ver-x86_64.AppImage"

# FUSE: the runtime mounts the image with it; without it the image is unpacked and run from there.
mode="mounted"
extra=()
if [ "${JD_APPIMAGE_NO_FUSE:-}" = 1 ] || ! { [ -c /dev/fuse ] && [ -r /dev/fuse ] && [ -w /dev/fuse ] && { command -v fusermount3 || command -v fusermount; } > /dev/null 2>&1; }; then
  mode="extract-and-run (no FUSE here)"
  extra=(--appimage-extract-and-run)
fi

# 1. unpack
x=$T/x
mkdir "$x"
(cd "$x" && timeout -k 5 300 "$img" --appimage-extract > "$T/extract.log" 2>&1) || { echo "appimage: FAILED; --appimage-extract: $(tail -n 2 "$T/extract.log" | tr '\n' ' ')"; exit 1; }
sq=$x/squashfs-root
[ -x "$sq/AppRun" ] || note "AppRun is missing or not executable"
prog=$sq/usr/bin/jeffdrive
[ -x "$prog" ] || note "usr/bin/jeffdrive is missing or not executable"
[ -f "$sq/usr/bin/qt.conf" ] || note "usr/bin/qt.conf is missing"

# the emblems the file manager marks name (app/marksettings.h): the scalable icon and the four sizes, all in the hicolor theme
for e in $(sed -n 's/^ *std::string emblem[A-Za-z]* = "\(jeffdrive-[a-z]*\)";.*/\1/p' "$root/app/marksettings.h"); do
  for f in scalable/emblems/$e.svg 16x16/emblems/$e.png 22x22/emblems/$e.png 24x24/emblems/$e.png 32x32/emblems/$e.png; do
    [ -s "$sq/usr/share/icons/hicolor/$f" ] || note "the emblem icon $f is not installed"
  done
done
# 2. desktop entry and icon
d=$sq/com.jeffoffice.jeffdrive.desktop
if [ ! -f "$d" ]; then note "the desktop entry is missing"
else
  cmp -s "$d" "$root/packaging/com.jeffoffice.jeffdrive.desktop" || note "the desktop entry differs from the repository's"
  icon=$(sed -n 's/^Icon=//p' "$d")
  [ -n "$icon" ] && [ -s "$sq/$icon.png" ] || note "the desktop entry's icon '$icon' is not at the top"
  [ -e "$sq/.DirIcon" ] || note ".DirIcon is missing"
  if command -v desktop-file-validate > /dev/null 2>&1; then
    desktop-file-validate "$d" > "$T/dfv" 2>&1 || note "desktop-file-validate: $(head -n 2 "$T/dfv" | tr '\n' ' ')"
    dfv=validated
  else dfv="not validated (no desktop-file-validate)"; fi
fi

# 3. license files, manifest texts, copyright file
doc=$sq/usr/share/doc/jeffdrive
for f in LICENSE ADDITIONAL-TERMS.md; do
  cmp -s "$root/$f" "$doc/$f" || note "$f is missing or differs from the repository's"
done
man=$root/resources/licenses/manifest.json
cmp -s "$man" "$doc/manifest.json" 2> /dev/null || note "manifest.json is missing or differs"
n=0
for t in $(awk '!/"platforms": *\[/ || /"platforms": *\[[^]]*"linux"/' "$man" | sed -n 's/.*"text": *"\([^"]*\)".*/\1/p' | grep -v '+'); do
  n=$((n + 1))
  cmp -s "$root/resources/licenses/$t" "$doc/$t" || note "license text $t is missing or differs"
done
[ "$n" -ge 1 ] || note "no license texts found in the manifest"
[ -s "$doc/copyright" ] || note "the copyright file is missing"

# 4. nothing refers to the build machine
if [ -x "$prog" ]; then
  rp=$(readelf -d "$prog" | sed -n 's/.*Library \(runpath\|rpath\): \[\(.*\)\].*/\2/p')
  [ "$rp" = '$ORIGIN/../lib' ] || note "the program's run path is '$rp', not \$ORIGIN/../lib"
fi
nelf=0
while IFS= read -r f; do
  head -c 4 "$f" | grep -q 'ELF' || continue
  nelf=$((nelf + 1))
  bp=$(readelf -d "$f" 2> /dev/null | sed -n 's/.*Library \(runpath\|rpath\): \[\(.*\)\].*/\2/p')
  case $bp in /*|*:/*) note "${f#$sq/} has an absolute run path '$bp'" ;; esac
done < <(find "$sq" -type f)
[ "$nelf" -ge 10 ] || note "only $nelf programs and libraries in the AppImage (Qt is not bundled?)"
if [ -x "$prog" ]; then
  env -u LD_LIBRARY_PATH ldd "$prog" > "$T/ldd" 2>&1
  grep -q 'not found' "$T/ldd" && note "the program needs a library that is not in the AppImage: $(grep 'not found' "$T/ldd" | head -n 2 | tr -s ' \t\n' ' ')"
  qtbad=""
  for q in $(awk '/libQt6/ {print $3}' "$T/ldd"); do
    case $(realpath "$q") in "$sq"/usr/lib/*) ;; *) qtbad="$qtbad $q" ;; esac
  done
  [ -z "$qtbad" ] || note "Qt libraries from outside the AppImage: $qtbad"
  grep -aqF -e "$root" "$prog" && note "the program contains this checkout's path $root"
fi
hits=$(grep -rIl -e '/home/' -e "$root" "$sq" 2> /dev/null | sed "s|^$sq/||" | head -n 3 | tr '\n' ' ')
[ -z "$hits" ] || note "text files that name /home/ or this checkout: $hits"

# 5. it starts, and turning autostart on records the AppImage file. The made-up home is short (a socket path is limited to 107 bytes).
h=$(mktemp -d /tmp/jdh.XXXXXX) || exit 1
chmod 700 "$h"
env -u LD_LIBRARY_PATH -u DBUS_SESSION_BUS_ADDRESS -u XDG_CONFIG_DIRS -u DISPLAY -u WAYLAND_DISPLAY -u APPIMAGE -u APPDIR -u SNAP \
  HOME="$h" XDG_CONFIG_HOME="$h/config" XDG_DATA_HOME="$h/data" XDG_CACHE_HOME="$h/cache" XDG_STATE_HOME="$h/state" \
  XDG_RUNTIME_DIR="$h" TMPDIR="$h" QT_QPA_PLATFORM=offscreen JD_DEMO_STATE=uptodate JD_QUIT_AFTER_MS=4000 JD_SET_AUTOSTART=on \
  timeout -k 5 90 dbus-run-session -- "$img" "${extra[@]}" > "$h/out.log" 2>&1 &
pid=$!
seen=0
for i in $(seq 150); do
  if ls "$h"/jeffdrive-* > /dev/null 2>&1; then seen=1; break; fi
  sleep 0.2
done
wait "$pid"; code=$?
if [ $seen -ne 1 ]; then note "start-up: the single-instance socket never appeared (exit $code): $(tail -n 3 "$h/out.log" | tr '\n' ' ')"
elif [ $code -ne 0 ]; then note "start-up: the program did not end cleanly (exit $code; 124 means it hung): $(tail -n 3 "$h/out.log" | tr '\n' ' ')"
else
  e=$h/config/autostart/jeffdrive.desktop
  if [ ! -f "$e" ]; then note "autostart: turning it on wrote no entry"
  else
    exec_line=$(sed -n 's/^Exec=//p' "$e")
    try_line=$(sed -n 's/^TryExec=//p' "$e")
    [ "$exec_line" = "$img --background" ] || note "autostart: Exec is '$exec_line', not the AppImage file '$img --background'"
    [ "$try_line" = "$img" ] || note "autostart: TryExec is '$try_line', not '$img'"
    command -v desktop-file-validate > /dev/null 2>&1 && ! desktop-file-validate "$e" > "$T/dfv2" 2>&1 && note "autostart entry: $(head -n 2 "$T/dfv2" | tr '\n' ' ')"
  fi
fi
rm -rf "$h"

[ -z "$bad" ] || { echo "appimage: FAILED$bad"; exit 1; }
echo "appimage: OK $(basename "$img") $(du -k "$img" | cut -f1) KB, $(find "$sq" -type f | wc -l) files, $((n + 3)) license files, desktop entry ($dfv), no build paths in $nelf binaries, started offscreen ($mode), autostart entry runs the AppImage file"
