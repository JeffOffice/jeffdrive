#!/usr/bin/env bash
# Makes jeffdrive_<version>_<arch>.deb from a finished build (it builds nothing). The package is its own, separate from jeffoffice's,
# and follows the family layout: the program, the Qt it was built with, and that Qt's plugins under /opt/jeffdrive; a /usr/bin/jeffdrive
# link; the desktop entry, the icon, and the docs (both license files, the manifest texts, the Debian copyright file) under /usr/share.
#
# Qt is collected here, without linuxdeploy (its "continuous" downloads are not pinned): ldd lists what the program and the chosen Qt
# plugins load, the libraries that come from the Qt folder are copied into /opt/jeffdrive/lib, and everything that comes from the system
# (libc, OpenSSL, X11, GL, ...) is left to the package's Depends, which dpkg-shlibdeps works out from the real files. The program's run
# path is then rewritten to $ORIGIN/../lib (the build's own Qt path is in it), and bin/qt.conf points Qt at the plugins beside it.
#
#   packaging/linux/build-deb.sh <build dir> <output dir>
#
# The build folder is the one cmake configured for the program (tools/check.sh's or CI's). Needs cmake, dpkg-deb, dpkg-shlibdeps, ldd,
# readelf, strip, and python3 (all of which a build machine has).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../.." && pwd)
[ $# -eq 2 ] || { echo "usage: build-deb.sh <build dir> <output dir>" >&2; exit 2; }
build=$(cd "$1" && pwd)
out=$(mkdir -p "$2" && cd "$2" && pwd)
ver=$("$src/packaging/version.sh")
arch=$(dpkg --print-architecture)
prog=$build/app/jeffdrive
[ -x "$prog" ] || { echo "build-deb: $prog is not built" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# 1. The files the install rules make (program, desktop entry, icon, docs), moved to where the package puts them.
cmake --install "$build" --prefix "$work/inst" > "$work/install.log" 2>&1 || { tail -n 5 "$work/install.log" >&2; exit 1; }
deb=$work/deb
opt=$deb/opt/jeffdrive
mkdir -p "$opt/bin" "$opt/lib" "$opt/plugins" "$deb/usr/bin" "$deb/DEBIAN"
cp -a "$work/inst/share" "$deb/usr/share"
# (the build folder's own program, not the installed one: cmake --install drops the run path, and the next step rewrites it)
install -m 0755 "$prog" "$opt/bin/jeffdrive"
strip --strip-unneeded "$opt/bin/jeffdrive"
ln -s /opt/jeffdrive/bin/jeffdrive "$deb/usr/bin/jeffdrive"
install -Dm644 "$here/copyright" "$deb/usr/share/doc/jeffdrive/copyright"

# 2. Qt: the run path, qt.conf, the plugins, and the libraries (packaging/linux/collect-qt.sh, shared with the AppImage).
. "$here/collect-qt.sh"
collect_qt "$prog" "$opt" "$work"

# 5. Depends: what the files link from the system, worked out by dpkg-shlibdeps, and libxcb-cursor0, which Qt's X11 plugin opens at run time.
mkdir -p "$work/sd/debian"
printf 'Source: jeffdrive\n\nPackage: jeffdrive\nArchitecture: any\n' > "$work/sd/debian/control"
elfs=(-e"$opt/bin/jeffdrive")
for f in $(find "$opt/lib" "$opt/plugins" -name '*.so*'); do elfs+=(-e"$f"); done
sd=$(cd "$work/sd" && dpkg-shlibdeps -O --ignore-missing-info -l"$opt/lib" "${elfs[@]}" 2> "$work/shlibdeps.log") || { tail -n 8 "$work/shlibdeps.log" >&2; exit 1; }
deps=${sd#shlibs:Depends=}
case ", $deps," in *", libxcb-cursor0"*) ;; *) deps="$deps, libxcb-cursor0" ;; esac   # (Qt opens it at run time)
deps="$deps, ca-certificates"

# The changelog Debian wants in every package: one entry for this version, dated by the checkout's last commit (the build time without git).
stamp=$(git -C "$src" log -1 --format=%cD 2> /dev/null || date -R)
mkdir -p "$deb/usr/share/doc/jeffdrive"
printf 'jeffdrive (%s) unstable; urgency=low\n\n  * Release %s.\n\n -- JeffOffice LLC <info@jeffoffice.com>  %s\n' "$ver" "$ver" "$stamp" | gzip -9n > "$deb/usr/share/doc/jeffdrive/changelog.gz"
# Debug symbols are not shipped.
find "$opt/lib" "$opt/plugins" -name '*.so*' -exec strip --strip-unneeded {} +

# The one sentence (the desktop entry's Comment) is the control file's description too.
sentence=$(sed -n 's/^Comment=//p' "$here/../com.jeffoffice.jeffdrive.desktop")
[ -n "$sentence" ] || { echo "build-deb: the desktop entry has no Comment" >&2; exit 1; }

# 6. Permissions, size, control file, and the package.
find "$deb" -type d -exec chmod 755 {} +
find "$deb" -type f ! -path "$opt/bin/jeffdrive" -exec chmod 644 {} +
size=$(du -sk "$deb" | cut -f1)
cat > "$deb/DEBIAN/control" <<CONTROL
Package: jeffdrive
Version: $ver
Section: net
Priority: optional
Architecture: $arch
Installed-Size: $size
Depends: $deps
Maintainer: JeffOffice LLC <info@jeffoffice.com>
Description: ${sentence%.}
 $sentence
CONTROL
rm -f "$out/jeffdrive_${ver}_${arch}.deb"
dpkg-deb --build --root-owner-group "$deb" "$out/jeffdrive_${ver}_${arch}.deb" > /dev/null
echo "build-deb: $out/jeffdrive_${ver}_${arch}.deb ($(du -k "$out/jeffdrive_${ver}_${arch}.deb" | cut -f1) KB, $(find "$deb" -type f | wc -l) files)"
