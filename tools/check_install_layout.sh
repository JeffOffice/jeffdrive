#!/bin/sh
# Installs the build into a temporary prefix (cmake --install) and checks the Linux layout: the program, its icon, the desktop entry,
# and the license files in share/doc/jeffdrive. It builds nothing: the build folder must already be built (tools/check.sh's folder, or
# CI's build/), and the caller caps memory and jobs. Prints one line, "install-layout: OK ..." or what is wrong; exit status 1 when wrong.
# The program has no --version option (and the check adds none), so its version is checked from the build's own cache and from the
# installed file's contents, not by running it.
# Usage: tools/check_install_layout.sh [build dir]      (default: build)
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
B=${1:-$root/build}
[ -f "$B/CMakeCache.txt" ] || { echo "install-layout: FAILED; $B is not a build folder"; exit 1; }
B=$(cd "$B" && pwd)
P=$(mktemp -d) || exit 1
trap 'rm -rf "$P"' EXIT
bad=""
note() { bad="$bad; $*"; }

ver=$("$root/packaging/version.sh") || { echo "install-layout: FAILED; packaging/version.sh failed"; exit 1; }
cached=$(sed -n 's/^CMAKE_PROJECT_VERSION:[A-Z]*=//p' "$B/CMakeCache.txt")
[ "$cached" = "$ver" ] || note "build folder was configured for version '$cached', version.sh says '$ver'"

if ! cmake --install "$B" --prefix "$P" > "$P.log" 2>&1; then
  echo "install-layout: FAILED; cmake --install failed: $(tail -n 3 "$P.log" | tr '\n' ' ')"
  rm -f "$P.log"; exit 1
fi
rm -f "$P.log"

# The Windows installer's "is running" messages name a tray menu entry ("choose Quit JeffDrive."): the program must still have it.
for f in packaging/windows/jeffdrive.iss packaging/windows/closedfirst.isi; do
  entry=$(sed -n 's/.*and choose \(.*\)\. Then click.*/\1/p' "$root/$f" | head -n 1)
  if [ -z "$entry" ]; then note "$f names no tray menu entry in its is-running message"
  elif ! grep -qF "\"$entry\"" "$root/app/traymenu.cpp"; then note "$f says to choose '$entry', which app/traymenu.cpp does not have"; fi
done

prog=$P/bin/jeffdrive
if [ ! -x "$prog" ]; then note "bin/jeffdrive is missing or not executable"
elif ! grep -aqF "$ver" "$prog"; then note "bin/jeffdrive does not contain the version $ver"; fi

doc=$P/share/doc/jeffdrive
for f in LICENSE ADDITIONAL-TERMS.md; do
  cmp -s "$root/$f" "$doc/$f" || note "$f is missing or differs from the repository's"
done
man=$root/resources/licenses/manifest.json
[ -f "$doc/manifest.json" ] && cmp -s "$man" "$doc/manifest.json" || note "manifest.json is missing or differs"
n=0
texts=$(awk '!/"platforms": *\[/ || /"platforms": *\[[^]]*"linux"/' "$man" | sed -n 's/.*"text": *"\([^"]*\)".*/\1/p' | tr '+' '\n' | grep -vx -e LICENSE -e ADDITIONAL-TERMS.md | sort -u)   # ("A+B" is two files)
for t in $texts; do
  n=$((n + 1))
  cmp -s "$root/resources/licenses/$t" "$doc/$t" || note "license text $t is missing or differs"
done
[ "$n" -ge 1 ] || note "no license texts found in the manifest"
# the owner-approved Qt notice: shown before Qt's license, so it must ship, byte-identical and with the approved hash
nsum=$(sha256sum "$root/resources/licenses/QT-NOTICE.txt" 2> /dev/null | cut -d' ' -f1)
[ "$nsum" = 649181886ace8dad211acb839f243f60fe9e89d60378d39bc6ffd8ad1667b54b ] || note "resources/licenses/QT-NOTICE.txt is not the approved text"
printf '%s\n' "$texts" | grep -qxF QT-NOTICE.txt || note "the manifest does not name QT-NOTICE.txt"
cmp -s "$root/resources/licenses/QT-NOTICE.txt" "$doc/QT-NOTICE.txt" || note "QT-NOTICE.txt is missing or differs from the repository's"
for f in $(ls "$doc"); do
  case $f in LICENSE|ADDITIONAL-TERMS.md|manifest.json) continue ;; esac
  printf '%s\n' "$texts" | grep -qxF -e "$f" || note "$f is installed in share/doc/jeffdrive but no manifest component names it"
done

d=$P/share/applications/com.jeffoffice.jeffdrive.desktop
if [ ! -f "$d" ]; then note "the desktop entry is missing"
else
  tryexec=$(sed -n 's/^TryExec=//p' "$d")
  [ -n "$tryexec" ] && [ -x "$P/bin/$tryexec" ] || note "the desktop entry has no TryExec naming an installed program"
  want=$(sed -n 's/^Comment=//p' "$root/packaging/com.jeffoffice.jeffdrive.desktop")
  [ -n "$want" ] && [ "$(sed -n 's/^Comment=//p' "$d")" = "$want" ] || note "the desktop entry has no Comment, or not the repository's"
  icon=$(sed -n 's/^Icon=//p' "$d")
  [ -n "$icon" ] && [ -s "$P/share/icons/hicolor/256x256/apps/$icon.png" ] || note "the desktop entry's icon '$icon' is not installed"
  if command -v desktop-file-validate > /dev/null 2>&1; then
    desktop-file-validate "$d" > "$P.dfv" 2>&1 || note "desktop-file-validate: $(head -n 2 "$P.dfv" | tr '\n' ' ')"
    rm -f "$P.dfv"
    v=validated
  else v="not validated (no desktop-file-validate)"; fi
fi

# the emblems the file manager marks name (app/marksettings.h): the scalable icon and the four sizes, all in the hicolor theme
for e in $(sed -n 's/^ *std::string emblem[A-Za-z]* = "\(jeffdrive-[a-z]*\)";.*/\1/p' "$root/app/marksettings.h"); do
  for f in scalable/emblems/$e.svg 16x16/emblems/$e.png 22x22/emblems/$e.png 24x24/emblems/$e.png 32x32/emblems/$e.png; do
    [ -s "$P/share/icons/hicolor/$f" ] || note "the emblem icon $f is not installed"
  done
done
if [ -n "$bad" ]; then echo "install-layout: FAILED$bad"; exit 1; fi
echo "install-layout: OK version $ver, program, icon, desktop entry ($v), $((n + 3)) license files"
