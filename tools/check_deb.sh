#!/bin/bash
# Checks a finished jeffdrive .deb (packaging/linux/build-deb.sh makes it) by unpacking it, never by installing it on this machine:
#  - the control fields (Package, Version = packaging/version.sh, Architecture, Maintainer, Depends), no maintainer scripts at all (nothing
#    runs at install: no network, no autostart entry; the app writes its own when the person turns it on), no autostart file in the package;
#  - both license files byte-identical to the repository's, every manifest text, the manifest, and the Debian copyright file;
#  - the desktop entry validates, the icon and the /usr/bin link are there;
#  - nothing refers to the build machine: the program's run path is only $ORIGIN/../lib, no library or plugin has an absolute run path,
#    every Qt library the program loads is the package's own, and no text file names /home/ or this checkout;
#  - the packaged program STARTS, offscreen, from the unpacked tree (see start_test);
#  - lintian's errors are only the listed expected ones;
#  - when docker works: apt installs the .deb in a clean container of this machine's release, the program starts there too, and removing
#    the package leaves no /opt/jeffdrive.
# Prints one line, "deb: OK ..." or "deb: FAILED; what is wrong"; exit status 1 when wrong. JD_DEB_NO_DOCKER=1 leaves the container part out.
# Usage: tools/check_deb.sh <file.deb>
set -u
root=$(cd "$(dirname "$0")/.." && pwd)

# The start-up test, also run inside the container (this file is mounted there and called with --start). The program is run from the
# tree <prefix>/opt/jeffdrive with a made-up home and XDG folders, under a private D-Bus session (it can never reach the real login
# keyring or the real autostart folder), offscreen, and bounded by timeout. The program has no command-line option to show it got
# anywhere, so two signals it already has are used: its single-instance socket (the file jeffdrive-<id> that the first copy makes in
# TMPDIR before it builds the tray and the window) must appear, and JD_QUIT_AFTER_MS (a developer switch in app/main.cpp that quits
# the event loop after a time) must end the program with exit status 0 (so the shell, tray, and window were built and the loop ran).
# JD_DEMO_STATE=uptodate keeps the real drive from starting (no network, no password store).
start_test() {
  local exe=$1/opt/jeffdrive/bin/jeffdrive h pid code seen=0 i
  [ -x "$exe" ] || { echo "no program at $exe"; return 1; }
  h=$(mktemp -d /tmp/jdh.XXXXXX) || return 1   # (short: a socket path is limited to 107 bytes)
  chmod 700 "$h"
  env -u LD_LIBRARY_PATH -u DBUS_SESSION_BUS_ADDRESS -u XDG_CONFIG_DIRS -u DISPLAY -u WAYLAND_DISPLAY \
    HOME="$h" XDG_CONFIG_HOME="$h/config" XDG_DATA_HOME="$h/data" XDG_CACHE_HOME="$h/cache" XDG_STATE_HOME="$h/state" \
    XDG_RUNTIME_DIR="$h" TMPDIR="$h" QT_QPA_PLATFORM=offscreen JD_DEMO_STATE=uptodate JD_QUIT_AFTER_MS=4000 \
    timeout -k 5 60 dbus-run-session -- "$exe" > "$h/out.log" 2>&1 &
  pid=$!
  for i in $(seq 100); do
    if ls "$h"/jeffdrive-* > /dev/null 2>&1; then seen=1; break; fi
    sleep 0.2
  done
  wait "$pid"; code=$?
  if [ $seen -ne 1 ]; then echo "the single-instance socket never appeared (exit $code): $(tail -n 3 "$h/out.log" | tr '\n' ' ')"; rm -rf "$h"; return 1; fi
  if [ $code -ne 0 ]; then echo "the program did not end cleanly (exit $code; 124 means it hung): $(tail -n 3 "$h/out.log" | tr '\n' ' ')"; rm -rf "$h"; return 1; fi
  if [ -e "$h/config/autostart" ]; then echo "the program made an autostart entry by itself"; rm -rf "$h"; return 1; fi
  rm -rf "$h"
}
if [ "${1:-}" = --start ]; then
  r=$(start_test "$2") || { echo "$r"; exit 1; }
  echo started; exit 0
fi

deb=${1:-}
[ -f "$deb" ] || { echo "deb: FAILED; usage: tools/check_deb.sh <file.deb>"; exit 1; }
deb=$(cd "$(dirname "$deb")" && pwd)/$(basename "$deb")
T=$(mktemp -d /tmp/jdd.XXXXXX) || exit 1
cname=jdchk-$$
cleanup() {
  command -v docker > /dev/null 2>&1 && docker rm -f "$cname" > /dev/null 2>&1
  rm -rf "$T"
}
trap cleanup EXIT
bad=""
note() { bad="$bad; $*"; }
fin() { echo "deb: FAILED$bad"; exit 1; }

# lintian errors that are expected for this package: the start of the message after "E: jeffdrive: ", a bar, and why.
allowed_lintian='description-synopsis-is-duplicated|the approved sentence is both the synopsis and the whole extended description
dir-or-file-in-opt|the package installs under /opt/jeffdrive with its own Qt, as the owner decided and the jeffoffice package does
embedded-library curl|libcurl is built into the program from a pinned source tarball (cmake/libcurl.cmake), on purpose
embedded-library libjpeg|libjpeg is inside Qt'"'"'s own JPEG plugin, which is bundled unmodified'

ver=$("$root/packaging/version.sh") || { echo "deb: FAILED; packaging/version.sh failed"; exit 1; }
x=$T/x
mkdir "$x"
dpkg-deb -x "$deb" "$x" 2> "$T/unpack.err" || { echo "deb: FAILED; dpkg-deb -x: $(head -n 2 "$T/unpack.err" | tr '\n' ' ')"; exit 1; }
field() { dpkg-deb -f "$deb" "$1" 2> /dev/null; }

# 1. control fields, and no scripts that run at install
[ "$(field Package)" = jeffdrive ] || note "Package is '$(field Package)', not jeffdrive"
[ "$(field Version)" = "$ver" ] || note "Version is '$(field Version)', version.sh says '$ver'"
[ "$(field Architecture)" = "$(dpkg --print-architecture)" ] || note "Architecture is '$(field Architecture)', this machine is $(dpkg --print-architecture)"
[ "$(field Maintainer)" = "JeffOffice LLC <info@jeffoffice.com>" ] || note "Maintainer is '$(field Maintainer)'"
[ -n "$(field Depends)" ] || note "Depends is empty"
case $(field Depends) in *libssl3*) ;; *) note "Depends does not name the system's OpenSSL (libssl3)" ;; esac
dpkg-deb -e "$deb" "$T/ctl" 2> /dev/null
for s in preinst postinst prerm postrm config triggers conffiles; do [ -e "$T/ctl/$s" ] && note "the package has a $s file (nothing may run at install)"; done
dpkg-deb -c "$deb" | awk '{print $6}' | grep -qi 'autostart' && note "the package contains an autostart entry"

# 2. license files, manifest texts, copyright file
doc=$x/usr/share/doc/jeffdrive
for f in LICENSE ADDITIONAL-TERMS.md; do
  cmp -s "$root/$f" "$doc/$f" || note "$f is missing or differs from the repository's"
done
man=$root/resources/licenses/manifest.json
cmp -s "$man" "$doc/manifest.json" 2> /dev/null || note "manifest.json is missing or differs"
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
# and nothing else is in the folder: a text that no manifest component names would be shown nowhere
for f in $(ls "$doc"); do
  case $f in LICENSE|ADDITIONAL-TERMS.md|manifest.json|copyright|changelog.gz) continue ;; esac
  printf '%s\n' "$texts" | grep -qxF -e "$f" || note "$f is in /usr/share/doc/jeffdrive but no manifest component names it"
done
# Every library the package bundles is claimed by a manifest component. The map is explicit: a new bundled library (or plugin) has no
# entry here, fails this check, and so cannot ship until someone says which component's license covers it and that component is in the
# manifest. Patterns are matched against the path under /opt/jeffdrive. (The program itself carries libsodium, libcurl, the JeffOffice
# code, and the Lucide icons inside its one file; no separate library file stands for them.)
bundled_map='lib/libQt6*|qt
lib/libicu*|icu
plugins/*|qt'
ids=$(sed -n 's/.*"id": *"\([^"]*\)".*/\1/p' "$man")
nb=0
while IFS= read -r f; do
  rel=${f#$x/opt/jeffdrive/}
  case $rel in lib/*|plugins/*) ;; *) continue ;; esac
  nb=$((nb + 1))
  owner=""
  while IFS='|' read -r pat id; do
    case $rel in $pat) owner=$id; break ;; esac
  done <<< "$bundled_map"
  if [ -z "$owner" ]; then note "bundled $rel is claimed by no entry of the license map in tools/check_deb.sh"
  elif ! printf '%s\n' "$ids" | grep -qx "$owner"; then note "bundled $rel is mapped to '$owner', which is not a component of the manifest"; fi
done < <(find "$x/opt/jeffdrive" -type f \( -name '*.so' -o -name '*.so.*' \))
[ "$nb" -ge 10 ] || note "only $nb bundled libraries found for the license map"
if [ -s "$doc/copyright" ]; then
  head -n 1 "$doc/copyright" | grep -q '^Format: ' || note "the copyright file is not in the machine-readable format"
  grep -q 'ADDITIONAL-TERMS.md' "$doc/copyright" || note "the copyright file does not name the Additional Terms"
else note "the copyright file is missing"; fi

# the emblems the file manager marks name (app/marksettings.h): the scalable icon and the four sizes, all in the hicolor theme
for e in $(sed -n 's/^ *std::string emblem[A-Za-z]* = "\(jeffdrive-[a-z]*\)";.*/\1/p' "$root/app/marksettings.h"); do
  for f in scalable/emblems/$e.svg 16x16/emblems/$e.png 22x22/emblems/$e.png 24x24/emblems/$e.png 32x32/emblems/$e.png; do
    [ -s "$x/usr/share/icons/hicolor/$f" ] || note "the emblem icon $f is not installed"
  done
done
# 3. desktop entry, icon, command link, program
d=$x/usr/share/applications/com.jeffoffice.jeffdrive.desktop
if [ ! -f "$d" ]; then note "the desktop entry is missing"
else
  [ "$(readlink "$x/usr/bin/jeffdrive")" = /opt/jeffdrive/bin/jeffdrive ] || note "/usr/bin/jeffdrive is not a link to /opt/jeffdrive/bin/jeffdrive"
  icon=$(sed -n 's/^Icon=//p' "$d")
  [ -n "$icon" ] && [ -s "$x/usr/share/icons/hicolor/256x256/apps/$icon.png" ] || note "the desktop entry's icon '$icon' is not installed"
  want=$(sed -n 's/^Comment=//p' "$root/packaging/com.jeffoffice.jeffdrive.desktop")   # (the one definition of the approved sentence)
  [ -n "$want" ] || note "the repository's desktop entry has no Comment"
  [ "$(sed -n 's/^Comment=//p' "$d")" = "$want" ] || note "the desktop entry's Comment differs from the repository's"
  [ "$(field Description)" = "${want%.}
 $want" ] || note "the control Description is not the approved sentence alone"
  if command -v desktop-file-validate > /dev/null 2>&1; then
    desktop-file-validate "$d" > "$T/dfv" 2>&1 || note "desktop-file-validate: $(head -n 2 "$T/dfv" | tr '\n' ' ')"
    dfv=validated
  else dfv="not validated (no desktop-file-validate)"; fi
fi
prog=$x/opt/jeffdrive/bin/jeffdrive
[ -x "$prog" ] || note "/opt/jeffdrive/bin/jeffdrive is missing or not executable"
[ -f "$x/opt/jeffdrive/bin/qt.conf" ] || note "bin/qt.conf is missing"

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
  case $bp in *[!A-Za-z0-9_\$/.:-]*) note "${f#$x/} has an odd run path '$bp'" ;; esac
  case $bp in /*|*:/*) note "${f#$x/} has an absolute run path '$bp'" ;; esac
done < <(find "$x" -type f)
[ "$nelf" -ge 10 ] || note "only $nelf programs and libraries in the package (Qt is not bundled?)"
if [ -x "$prog" ]; then
  env -u LD_LIBRARY_PATH ldd "$prog" > "$T/ldd" 2>&1
  grep -q 'not found' "$T/ldd" && note "the program needs a library that is not in the package: $(grep 'not found' "$T/ldd" | head -n 2 | tr -s ' \t\n' ' ')"
  qtbad=""
  for q in $(awk '/libQt6/ {print $3}' "$T/ldd"); do
    case $(realpath "$q") in "$x"/opt/jeffdrive/lib/*) ;; *) qtbad="$qtbad $q" ;; esac
  done
  [ -z "$qtbad" ] || note "Qt libraries from outside the package: $qtbad"
fi
if [ -x "$prog" ] && grep -aqF -e "$root" "$prog"; then note "the program contains this checkout's path $root"; fi
hits=$(grep -rIl -e '/home/' -e "$root" "$x" 2> /dev/null | sed "s|^$x/||" | head -n 3 | tr '\n' ' ')
[ -z "$hits" ] || note "text files that name /home/ or this checkout: $hits"

# 5. the packaged program starts
st=$(start_test "$x") || note "start-up: $st"

# 6. lintian
lint="lintian not run (not installed)"
if command -v lintian > /dev/null 2>&1; then
  lintian "$deb" > "$T/lintian" 2>&1
  ne=0; nw=0; skipped=0
  while IFS= read -r line; do
    case $line in
      E:*) rest=${line#E: jeffdrive: }; ok=0
           while IFS='|' read -r key why; do case $rest in "$key"*) ok=1 ;; esac; done <<< "$allowed_lintian"
           if [ $ok = 1 ]; then skipped=$((skipped + 1)); else ne=$((ne + 1)); [ $ne -gt 3 ] || note "lintian error: $rest"; fi ;;
      W:*) nw=$((nw + 1)) ;;
    esac
  done < "$T/lintian"
  lint="lintian $ne errors ($skipped expected), $nw warnings"
fi

# 7. a clean container of this machine's release: apt installs the .deb, the program starts, removing the package leaves nothing
cont="no container (docker not usable)"
img=""
. /etc/os-release 2> /dev/null
case "${ID:-}:${VERSION_ID:-}" in
  debian:13) img=debian:trixie-slim ;;
  debian:12) img=debian:bookworm-slim ;;
  ubuntu:*) img=ubuntu:$VERSION_ID ;;
esac
if [ "${JD_DEB_NO_DOCKER:-}" = 1 ]; then cont="container part left out (JD_DEB_NO_DOCKER)"
elif [ -n "$img" ] && command -v docker > /dev/null 2>&1 && timeout 60 docker info > /dev/null 2>&1; then
  cat > "$T/in-container.sh" <<'INNER'
set -e
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq > /dev/null
before=$(dpkg-query -f '.\n' -W | wc -l)
apt-get install -y -qq --no-install-recommends /pkg/jeffdrive.deb > /tmp/apt-install.log 2>&1 || { tail -n 5 /tmp/apt-install.log; echo "apt could not install the package"; exit 1; }
after=$(dpkg-query -f '.\n' -W | wc -l)
echo "pulled $((after - before))"
# (the tools the start-up test needs: not dependencies of the package)
apt-get install -y -qq --no-install-recommends dbus-daemon fonts-dejavu-core > /dev/null 2>&1 || { echo "apt could not install dbus-daemon"; exit 1; }
test -x /usr/bin/jeffdrive
bash /chk/check_deb.sh --start / || exit 1
apt-get remove -y -qq jeffdrive > /dev/null 2>&1
if [ -e /opt/jeffdrive ]; then echo "/opt/jeffdrive is still there after removing the package"; ls -R /opt/jeffdrive | head -n 5; exit 1; fi
if [ -e /usr/bin/jeffdrive ] || [ -e /usr/share/doc/jeffdrive ]; then echo "files of the package are left after removing it"; exit 1; fi
echo removed
INNER
  if timeout -k 10 1200 docker run --rm --name "$cname" -v "$deb:/pkg/jeffdrive.deb:ro" -v "$T/in-container.sh:/chk/in-container.sh:ro" \
       -v "$root/tools/check_deb.sh:/chk/check_deb.sh:ro" "$img" sh /chk/in-container.sh > "$T/container.log" 2>&1; then
    cont="$img: apt installed it ($(sed -n 's/^pulled //p' "$T/container.log") packages in all), started, removed cleanly"
  else note "container $img: $(tail -n 4 "$T/container.log" | tr '\n' ' ')"; fi
fi

[ -z "$bad" ] || fin
size=$(du -k "$deb" | cut -f1)
echo "deb: OK $(basename "$deb") ${size} KB, $(dpkg-deb -c "$deb" | grep -vc '/$') files, control, $((n + 3)) license files, desktop entry ($dfv), no build paths in $nelf binaries, started offscreen, $lint, $cont"
