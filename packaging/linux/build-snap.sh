#!/usr/bin/env bash
# Makes jeffdrive_<version>_amd64.snap from a finished build (it compiles nothing). The tree is the one the .deb has under /opt/jeffdrive: the
# program as the tests ran it, the Qt it was built with and the same Qt plugin allowlist (packaging/linux/collect-qt.sh), plus the docs and
# the desktop entry. snap/snapcraft.yaml (a "nil" part) copies that tree into the snap and stages the few system libraries Qt opens from
# Ubuntu's archive. The build folder MUST come from Ubuntu 24.04 (the CI runner): the snap runs on core24's glibc, which an older or a
# newer system's build can miss or exceed.
#
#   packaging/linux/build-snap.sh <build dir> <output dir>
#
# Stages <output dir>/project (snap/snapcraft.yaml, the tree, and the two files the version and the icon are read from) and, unless
# JD_SNAP_STAGE_ONLY=1, runs `snapcraft pack` there (snapcraft with LXD, or the snapcore/action-build action; nothing talks to the Snap
# Store: that needs a login, and none is used). Needs what build-deb.sh needs.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../.." && pwd)
[ $# -eq 2 ] || { echo "usage: build-snap.sh <build dir> <output dir>" >&2; exit 2; }
build=$(cd "$1" && pwd)
out=$(mkdir -p "$2" && cd "$2" && pwd)
ver=$("$src/packaging/version.sh")
prog=$build/app/jeffdrive
[ -x "$prog" ] || { echo "build-snap: $prog is not built" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
proj=$out/project
rm -rf "$proj"
tree=$proj/snap-tree
opt=$tree/opt/jeffdrive
mkdir -p "$opt/bin" "$opt/lib" "$opt/plugins" "$proj/snap" "$proj/packaging" "$proj/resources"

cmake --install "$build" --prefix "$work/inst" > "$work/install.log" 2>&1 || { tail -n 5 "$work/install.log" >&2; exit 1; }
cp -a "$work/inst/share" "$tree/usr_share_tmp" && mkdir -p "$tree/usr" && mv "$tree/usr_share_tmp" "$tree/usr/share"
install -m 0755 "$prog" "$opt/bin/jeffdrive"
strip --strip-unneeded "$opt/bin/jeffdrive"
. "$here/collect-qt.sh"
collect_qt "$prog" "$opt" "$work"
find "$opt/lib" "$opt/plugins" -name '*.so*' -exec strip --strip-unneeded {} +

# The desktop entry as a snap wants it: the icon is a path inside the snap, and TryExec (a command name on the host's PATH) goes.
d=$tree/usr/share/applications/com.jeffoffice.jeffdrive.desktop
[ -f "$d" ] || { echo "build-snap: no desktop entry installed" >&2; exit 1; }
sed -i -e 's|^Icon=.*|Icon=${SNAP}/usr/share/icons/hicolor/256x256/apps/jeffdrive.png|' -e '/^TryExec=/d' "$d"
find "$tree" -type d -exec chmod 755 {} +
find "$tree" -type f ! -path "$opt/bin/jeffdrive" -exec chmod 644 {} +

# The system packages to stage: what dpkg-shlibdeps says the staged files link (the same call as build-deb.sh step 5, so the snap holds what
# the .deb depends on), and libxcb-cursor0 and fontconfig-config, which Qt and fontconfig open at run time. Versions and alternatives
# ("a (>= 1) | b" is "a") are dropped; libc6, libgcc-s1, and libstdc++6 are core24's own. Anything else is staged, also what core24 might have.
mkdir -p "$work/sd/debian"
printf 'Source: jeffdrive\n\nPackage: jeffdrive\nArchitecture: any\n' > "$work/sd/debian/control"
elfs=(-e"$opt/bin/jeffdrive")
for f in $(find "$opt/lib" "$opt/plugins" -name '*.so*'); do elfs+=(-e"$f"); done
sd=$(cd "$work/sd" && dpkg-shlibdeps -O --ignore-missing-info -l"$opt/lib" "${elfs[@]}" 2> "$work/shlibdeps.log") || { tail -n 8 "$work/shlibdeps.log" >&2; exit 1; }
pkgs=$( { printf '%s\n' "${sd#shlibs:Depends=}" | tr ',' '\n'; printf 'libxcb-cursor0\nfontconfig-config\n'; } \
  | sed -e 's/([^)]*)//g' -e 's/|.*//' -e 's/^ *//' -e 's/ *$//' | grep -vx -e '' -e libc6 -e libgcc-s1 -e 'libstdc++6' | sort -u)
[ "$(printf '%s\n' "$pkgs" | wc -l)" -ge 10 ] || { echo "build-snap: only these packages came out of dpkg-shlibdeps: $pkgs" >&2; exit 1; }
cp "$src/snap/snapcraft.yaml" "$proj/snap/snapcraft.yaml"
grep -q '^    # BEGIN stage-packages$' "$proj/snap/snapcraft.yaml" && grep -q '^    # END stage-packages$' "$proj/snap/snapcraft.yaml" || { echo "build-snap: snapcraft.yaml has no stage-packages markers" >&2; exit 1; }
printf '%s\n' "$pkgs" > "$work/pkgs"
awk -v list="$work/pkgs" '/^    # BEGIN stage-packages$/ {print; print "    stage-packages:"; while ((getline p < list) > 0) print "      - " p; skip = 1; next}
  /^    # END stage-packages$/ {skip = 0} !skip {print}' "$proj/snap/snapcraft.yaml" > "$work/snapcraft.yaml" && cp "$work/snapcraft.yaml" "$proj/snap/snapcraft.yaml"
echo "build-snap: stage-packages from dpkg-shlibdeps: $(tr '\n' ' ' < "$work/pkgs")"
cp "$src/packaging/version.sh" "$proj/packaging/version.sh"
cp "$src/CMakeLists.txt" "$proj/CMakeLists.txt"
cp "$src/resources/app.png" "$proj/resources/app.png"
echo "build-snap: staged $proj ($(find "$tree" -type f | wc -l) files)"
[ "${JD_SNAP_STAGE_ONLY:-}" != 1 ] || exit 0
command -v snapcraft > /dev/null 2>&1 || { echo "build-snap: snapcraft is not installed here (JD_SNAP_STAGE_ONLY=1 stops after staging)" >&2; exit 1; }
(cd "$proj" && snapcraft pack --output "$out/jeffdrive_${ver}_amd64.snap")
echo "build-snap: $out/jeffdrive_${ver}_amd64.snap"
