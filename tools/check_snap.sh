#!/bin/bash
# Checks a finished jeffdrive .snap (packaging/linux/build-snap.sh and snapcraft make it) by unpacking it with unsquashfs, never by
# installing it (this machine has no snapd, and nothing here talks to the Snap Store):
#  - meta/snap.yaml: name, version = packaging/version.sh, base core24, confinement strict, the description (the approved sentence),
#    and EXACTLY the plug list below, nothing more; no autostart key (start at sign-in is not offered in a snap); a desktop entry that
#    validates, with its icon inside the snap;
#  - both license files byte-identical to the repository's, every manifest text for Linux, the manifest, the owner-approved Qt notice;
#  - every bundled library under opt/jeffdrive is claimed by a manifest component (the same explicit map as check_deb.sh), and the libraries
#    staged from Ubuntu's archive come with the list snapcraft records of them (snap/manifest.yaml);
#  - nothing refers to the build machine: run paths, Qt from the snap's own folder, no text naming /home/ or this checkout;
#  - the program STARTS, offscreen, from the unpacked tree, as the .deb check does, with SNAP set (as a snap's program sees it).
# WHAT THIS DOES NOT PROVE: the files, not the confinement. Started from a plain folder it is not under AppArmor, seccomp, the private /tmp,
# the remapped HOME, or the interface connections, and it uses this machine's libc and host libraries where a snap uses core24's. Whether
# the plugs are enough (tray, password store, file dialog, fonts) is shown only by installing the snap on a machine with snapd.
#
# What breaks without each plug (documented = snapd's interface documentation; inferred = from the program's code, not tried in a snap):
#   home                      the sync folder in the home folder cannot be read or written (documented: non-hidden files only)
#   removable-media           a sync folder on a USB drive or other disk (/media, /mnt, /run/media) is refused (documented: never auto-connected)
#   network                   no connection to the storage at all (documented)
#   password-manager-service  the keys cannot be kept or read: setup stops with the password-store sentences (documented: not auto-connected)
#   desktop, desktop-legacy   no host fonts and themes, no file-chooser portal, no input methods or accessibility bus (documented)
#   unity7                    no tray icon: the StatusNotifierItem rules live there (inferred: Electron and Qt snaps with trays plug it)
#   x11, wayland              no window on one of the two display servers (documented)
# Prints one line, "snap: OK ..." or "snap: FAILED; what is wrong"; exit status 1 when wrong.
# Usage: tools/check_snap.sh <jeffdrive_version_amd64.snap>
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
want_plugs='desktop desktop-legacy home network password-manager-service removable-media unity7 wayland x11'

# The start-up test (as in check_deb.sh, with SNAP set): a made-up home and XDG folders, a private D-Bus session, offscreen, bounded.
start_test() {
  local x=$1 exe=$1/opt/jeffdrive/bin/jeffdrive h pid code seen=0 i ll=""
  [ -x "$exe" ] || { echo "no program at $exe"; return 1; }
  [ -d "$x/usr/lib/x86_64-linux-gnu" ] && ll=$x/usr/lib/x86_64-linux-gnu
  h=$(mktemp -d /tmp/jdh.XXXXXX) || return 1
  chmod 700 "$h"
  env -u LD_LIBRARY_PATH -u DBUS_SESSION_BUS_ADDRESS -u XDG_CONFIG_DIRS -u DISPLAY -u WAYLAND_DISPLAY \
    ${ll:+LD_LIBRARY_PATH=$ll} SNAP="$x" HOME="$h" XDG_CONFIG_HOME="$h/config" XDG_DATA_HOME="$h/data" XDG_CACHE_HOME="$h/cache" XDG_STATE_HOME="$h/state" \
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
  if [ -e "$h/config/autostart" ]; then echo "the program made an autostart entry by itself (inside a snap)"; rm -rf "$h"; return 1; fi
  # (with SNAP set Qt may ask the desktop portal, and the bus starts the document portal, which mounts $h/doc: let go of it first)
  fusermount3 -u -z "$h/doc" 2> /dev/null || fusermount -u -z "$h/doc" 2> /dev/null
  rm -rf "$h" 2> /dev/null
  return 0
}

# (a runner's python3 may be a toolcache one without PyYAML; the system's /usr/bin/python3 has it once python3-yaml is installed)
PY=""
for c in python3 /usr/bin/python3; do
  if "$c" -I -c 'import yaml' > /dev/null 2>&1; then PY=$c; break; fi
done
snap=${1:-}
[ -f "$snap" ] || { echo "snap: FAILED; usage: tools/check_snap.sh <file.snap>"; exit 1; }
snap=$(cd "$(dirname "$snap")" && pwd)/$(basename "$snap")
command -v unsquashfs > /dev/null 2>&1 || PATH=$PATH:$HOME/.local/bin
command -v unsquashfs > /dev/null 2>&1 || { echo "snap: FAILED; unsquashfs is not installed"; exit 1; }
T=$(mktemp -d /tmp/jds.XXXXXX) || exit 1
trap 'rm -rf "$T"' EXIT
bad=""
note() { bad="$bad; $*"; }
fin() { echo "snap: FAILED$bad"; exit 1; }
ver=$("$root/packaging/version.sh") || { echo "snap: FAILED; packaging/version.sh failed"; exit 1; }
x=$T/x
unsquashfs -no-progress -d "$x" "$snap" > "$T/unpack.log" 2>&1 || { echo "snap: FAILED; unsquashfs: $(tail -n 2 "$T/unpack.log" | tr '\n' ' ')"; exit 1; }
chmod -R u+rwX "$x"

# 1. meta/snap.yaml
y=$x/meta/snap.yaml
if [ ! -f "$y" ]; then note "meta/snap.yaml is missing"; fin; fi
yget() { "$PY" -I - "$y" "$1" <<'PY'
import sys, yaml
d = yaml.safe_load(open(sys.argv[1]))
for k in sys.argv[2].split('.'):
    d = d.get(k) if isinstance(d, dict) else None
if isinstance(d, list): d = ' '.join(sorted(map(str, d)))
print('' if d is None else str(d).strip())
PY
}
echo "snap: top level of the unpacked snap: $(ls "$x" | tr '\n' ' ')"; echo "snap: meta/: $(ls "$x/meta" 2>&1 | tr '\n' ' ')"
if [ -z "$PY" ]; then note "no python3 with PyYAML (install python3-yaml)"; sed 's/^/snap: snap.yaml| /' "$y"; fin; fi
"$PY" -I -c 'import sys,yaml;yaml.safe_load(open(sys.argv[1]))' "$y" > "$T/yamlerr" 2>&1 || { note "meta/snap.yaml does not parse: $(tail -n 2 "$T/yamlerr" | tr '\n' ' ')"; sed 's/^/snap: snap.yaml| /' "$y"; fin; }
[ "$(yget name)" = jeffdrive ] || note "name is '$(yget name)', not jeffdrive"
[ "$(yget version)" = "$ver" ] || note "version is '$(yget version)', version.sh says '$ver'"
[ "$(yget base)" = core24 ] || note "base is '$(yget base)', not core24"
[ "$(yget confinement)" = strict ] || note "confinement is '$(yget confinement)', not strict"
want=$(sed -n 's/^Comment=//p' "$root/packaging/com.jeffoffice.jeffdrive.desktop")   # (the one definition of the approved sentence)
[ -n "$want" ] || note "the repository's desktop entry has no Comment"
[ "$(yget description)" = "$want" ] || note "the description is not the approved sentence alone"
[ "$(yget apps.jeffdrive.plugs)" = "$want_plugs" ] || note "the plugs are '$(yget apps.jeffdrive.plugs)', not exactly '$want_plugs'"
[ "$(yget plugs)" = "" ] || [ "$(yget plugs)" = "$want_plugs" ] || note "top-level plugs differ: $(yget plugs)"
[ "$("$PY" -I -c 'import sys,yaml;print(len(yaml.safe_load(open(sys.argv[1])).get("apps",{})))' "$y")" = 1 ] || note "the snap has other apps than jeffdrive"
grep -q 'autostart' "$y" && note "meta/snap.yaml declares autostart (not offered in a snap)"
grep -qE '^(daemon|passthrough):' "$y" && note "meta/snap.yaml has a daemon or passthrough entry"

# 2. license files, manifest texts
doc=$x/usr/share/doc/jeffdrive
man=$root/resources/licenses/manifest.json
for f in LICENSE ADDITIONAL-TERMS.md; do
  cmp -s "$root/$f" "$doc/$f" || note "$f is missing or differs from the repository's"
done
cmp -s "$man" "$doc/manifest.json" 2> /dev/null || note "manifest.json is missing or differs"
n=0
texts=$(awk '!/"platforms": *\[/ || /"platforms": *\[[^]]*"linux"/' "$man" | sed -n 's/.*"text": *"\([^"]*\)".*/\1/p' | tr '+' '\n' | grep -vx -e LICENSE -e ADDITIONAL-TERMS.md | sort -u)
for t in $texts; do
  n=$((n + 1))
  cmp -s "$root/resources/licenses/$t" "$doc/$t" || note "license text $t is missing or differs"
done
[ "$n" -ge 1 ] || note "no license texts found in the manifest"
nsum=$(sha256sum "$root/resources/licenses/QT-NOTICE.txt" 2> /dev/null | cut -d' ' -f1)
[ "$nsum" = 649181886ace8dad211acb839f243f60fe9e89d60378d39bc6ffd8ad1667b54b ] || note "resources/licenses/QT-NOTICE.txt is not the approved text"
printf '%s\n' "$texts" | grep -qxF QT-NOTICE.txt || note "the manifest does not name QT-NOTICE.txt"
cmp -s "$root/resources/licenses/QT-NOTICE.txt" "$doc/QT-NOTICE.txt" || note "QT-NOTICE.txt is missing or differs from the repository's"
for f in $(ls "$doc" 2> /dev/null); do
  case $f in LICENSE|ADDITIONAL-TERMS.md|manifest.json) continue ;; esac
  printf '%s\n' "$texts" | grep -qxF -e "$f" || note "$f is in usr/share/doc/jeffdrive but no manifest component names it"
done
# Every library under opt/jeffdrive is claimed by a manifest component (the map of check_deb.sh: a new library has no entry and fails).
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
  if [ -z "$owner" ]; then note "bundled $rel is claimed by no entry of the license map in tools/check_snap.sh"
  elif ! printf '%s\n' "$ids" | grep -qx "$owner"; then note "bundled $rel is mapped to '$owner', which is not a component of the manifest"; fi
done < <(find "$x/opt/jeffdrive" -type f \( -name '*.so' -o -name '*.so.*' \))
[ "$nb" -ge 10 ] || note "only $nb bundled libraries found for the license map"
# Libraries staged from Ubuntu's archive (not in the manifest, as the .deb leaves them to Depends): snapcraft must have listed their packages.
ns=$(find "$x/usr/lib" -type f -name '*.so*' 2> /dev/null | wc -l)
if [ "$ns" -gt 0 ] && ! grep -q 'stage-packages' "$x/snap/manifest.yaml" 2> /dev/null; then note "$ns staged libraries but no stage-packages list in snap/manifest.yaml"; fi

# 3. desktop entry, icon
d=$x/usr/share/applications/com.jeffoffice.jeffdrive.desktop
if [ ! -f "$d" ]; then note "the desktop entry is missing"
else
  icon=$(sed -n 's/^Icon=//p' "$d")
  case $icon in '${SNAP}/'*) [ -s "$x/${icon#'${SNAP}/'}" ] || note "the desktop entry's icon '$icon' is not in the snap" ;; *) note "the desktop entry's Icon '$icon' is not a path inside the snap" ;; esac
  [ "$(sed -n 's/^Comment=//p' "$d")" = "$want" ] || note "the desktop entry's Comment differs from the repository's"
  if command -v desktop-file-validate > /dev/null 2>&1; then
    # (the ${SNAP} path is replaced by snapd; the validator wants an absolute one)
    sed "s|\${SNAP}|$x|" "$d" > "$T/e.desktop"
    desktop-file-validate "$T/e.desktop" > "$T/dfv" 2>&1 || note "desktop-file-validate: $(head -n 2 "$T/dfv" | tr '\n' ' ')"
    dfv=validated
  else dfv="not validated (no desktop-file-validate)"; fi
fi
prog=$x/opt/jeffdrive/bin/jeffdrive
[ -x "$prog" ] || note "opt/jeffdrive/bin/jeffdrive is missing or not executable"
[ -f "$x/opt/jeffdrive/bin/qt.conf" ] || note "bin/qt.conf is missing"
[ "$(yget apps.jeffdrive.command)" != "" ] || note "the app has no command"

# 4. nothing refers to the build machine
if [ -x "$prog" ]; then
  rp=$(readelf -d "$prog" | sed -n 's/.*Library \(runpath\|rpath\): \[\(.*\)\].*/\2/p')
  [ "$rp" = '$ORIGIN/../lib' ] || note "the program's run path is '$rp', not \$ORIGIN/../lib"
fi
nelf=0
while IFS= read -r f; do
  head -c 4 "$f" | grep -q 'ELF' || continue
  case $f in "$x"/opt/jeffdrive/*) ;; *) continue ;; esac
  nelf=$((nelf + 1))
  bp=$(readelf -d "$f" 2> /dev/null | sed -n 's/.*Library \(runpath\|rpath\): \[\(.*\)\].*/\2/p')
  case $bp in *[!A-Za-z0-9_\$/.:-]*) note "${f#$x/} has an odd run path '$bp'" ;; esac
  case $bp in /*|*:/*) note "${f#$x/} has an absolute run path '$bp'" ;; esac
done < <(find "$x" -type f -not -type l)
[ "$nelf" -ge 10 ] || note "only $nelf programs and libraries under opt/jeffdrive (Qt is not bundled?)"
if [ -x "$prog" ]; then
  ll=""; [ -d "$x/usr/lib/x86_64-linux-gnu" ] && ll=$x/usr/lib/x86_64-linux-gnu
  env -u LD_LIBRARY_PATH ${ll:+LD_LIBRARY_PATH=$ll} ldd "$prog" > "$T/ldd" 2>&1
  grep -q 'not found' "$T/ldd" && note "the program needs a library that is not in the snap or on this system: $(grep 'not found' "$T/ldd" | head -n 2 | tr -s ' \t\n' ' ')"
  qtbad=""
  for q in $(awk '/libQt6/ {print $3}' "$T/ldd"); do
    case $(realpath "$q") in "$x"/opt/jeffdrive/lib/*) ;; *) qtbad="$qtbad $q" ;; esac
  done
  [ -z "$qtbad" ] || note "Qt libraries from outside the snap: $qtbad"
fi
if [ -x "$prog" ] && grep -aqF -e "$root" "$prog"; then note "the program contains this checkout's path $root"; fi
hits=$(grep -rIl -e '/home/' -e "$root" "$x" 2> /dev/null | sed "s|^$x/||" | head -n 3 | tr '\n' ' ')
[ -z "$hits" ] || note "text files that name /home/ or this checkout: $hits"

# 5. the program starts (outside confinement: see the header)
st=$(start_test "$x") || note "start-up: $st"

[ -z "$bad" ] || fin
size=$(du -k "$snap" | cut -f1)
echo "snap: size $size KB; largest in the snap: $(du -k -d 3 "$x" 2> /dev/null | sort -rn | sed -n '2,11p' | awk '{printf "%s=%dK ", $2, $1}' | sed "s|$x/||g")"
echo "snap: OK $(basename "$snap") ${size} KB, $(find "$x" -type f | wc -l) files, meta/snap.yaml (strict, 9 plugs), $((n + 3)) license files, desktop entry ($dfv), no build paths in $nelf binaries, started offscreen outside confinement"
