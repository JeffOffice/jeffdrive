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

# Where this build's Qt is (the folder libQt6Core comes from).
qtcore=$(ldd "$prog" | awk '/libQt6Core\.so/ {print $3}')
[ -n "$qtcore" ] || { echo "build-deb: the program does not load Qt" >&2; exit 1; }
qtlib=$(dirname "$(readlink -f "$qtcore")")
qtroot=$(dirname "$qtlib")
qtplug=$qtroot/plugins
[ -d "$qtplug" ] || { echo "build-deb: no plugins folder at $qtplug" >&2; exit 1; }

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

# 2. The run path: only the package's own lib folder (the install keeps the build machine's Qt path). The new text is written over the
# old one in the dynamic string table and the rest of it is zeroed, so it must be no longer than what it replaces.
python3 -I - "$opt/bin/jeffdrive" '$ORIGIN/../lib' <<'PY'
import struct, sys
path, new = sys.argv[1], sys.argv[2].encode()
d = bytearray(open(path, 'rb').read())
assert d[:4] == b'\x7fELF' and d[4] == 2 and d[5] == 1, 'not a 64-bit little-endian ELF file'
shoff, = struct.unpack_from('<Q', d, 0x28)
shentsize, shnum = struct.unpack_from('<HH', d, 0x3a)
secs = [struct.unpack_from('<IIQQQQIIQQ', d, shoff + i * shentsize) for i in range(shnum)]
dyn = next(s for s in secs if s[1] == 6)               # SHT_DYNAMIC
strtab = secs[dyn[6]]                                   # sh_link
done = 0
for off in range(dyn[4], dyn[4] + dyn[5], 16):
    tag, val = struct.unpack_from('<qQ', d, off)
    if tag in (15, 29):                                 # DT_RPATH, DT_RUNPATH
        at = strtab[4] + val
        end = d.index(b'\0', at)
        if len(new) > end - at: sys.exit('the new run path is longer than the old one')
        d[at:end] = new + b'\0' * (end - at - len(new))
        done += 1
if not done: sys.exit('the build\'s program has no run path to rewrite (a Qt outside the system folders is expected)')
open(path, 'wb').write(d)
PY
rp=$(readelf -d "$opt/bin/jeffdrive" | sed -n 's/.*Library \(runpath\|rpath\): \[\(.*\)\].*/\2/p' | head -n 1)
[ "$rp" = '$ORIGIN/../lib' ] || { echo "build-deb: the run path is '$rp'" >&2; exit 1; }
# Qt reads this file beside the program: its prefix is the package's own folder, not the one Qt was built in.
cat > "$opt/bin/qt.conf" <<'CONF'
[Paths]
Prefix = ..
Plugins = plugins
Libraries = lib
CONF

# 3. The Qt plugins: the platforms (X11, Wayland, and offscreen, which scripted runs and the package check use), the OpenSSL TLS backend,
# SVG images and icons, the system theme and input methods, network status.
plugins=(platforms/libqxcb.so platforms/libqoffscreen.so platforms/libqwayland-generic.so
         wayland-shell-integration/libxdg-shell.so wayland-decoration-client/libbradient.so wayland-graphics-integration-client/libshm-emulation-server.so
         xcbglintegrations/libqxcb-glx-integration.so xcbglintegrations/libqxcb-egl-integration.so
         platforminputcontexts/libcomposeplatforminputcontextplugin.so platforminputcontexts/libibusplatforminputcontextplugin.so
         platformthemes/libqxdgdesktopportal.so tls/libqopensslbackend.so tls/libqcertonlybackend.so
         iconengines/libqsvgicon.so imageformats/libqsvg.so imageformats/libqjpeg.so imageformats/libqgif.so imageformats/libqico.so
         networkinformation/libqglib.so networkinformation/libqnetworkmanager.so)
for p in "${plugins[@]}"; do
  [ -f "$qtplug/$p" ] || { echo "build-deb: this Qt has no plugin $p" >&2; exit 1; }
  install -Dm644 "$qtplug/$p" "$opt/plugins/$p"
done

# 4. The libraries from the Qt folder that the program and the plugins load, and those they load in turn.
need() { LD_LIBRARY_PATH=$qtlib ldd "$1" | awk -v q="$qtroot/" 'index($3, q) == 1 {print $1 " " $3}'; }
{ need "$prog"; find "$opt/plugins" -name '*.so' | while read -r f; do need "$f"; done; } | sort -u > "$work/libs"
while [ -s "$work/libs" ]; do
  while read -r name path; do
    [ -e "$opt/lib/$name" ] || install -m 0644 "$(readlink -f "$path")" "$opt/lib/$name"
  done < "$work/libs"
  find "$opt/lib" -name '*.so*' | while read -r f; do need "$f"; done | sort -u | while read -r name path; do
    [ -e "$opt/lib/$name" ] || echo "$name $path"
  done > "$work/libs.next"
  mv "$work/libs.next" "$work/libs"
done
# Everything must resolve from the package and the system alone.
for f in "$opt/bin/jeffdrive" $(find "$opt/lib" "$opt/plugins" -name '*.so*'); do
  if env -u LD_LIBRARY_PATH ldd "$f" 2>&1 | grep -q 'not found'; then
    echo "build-deb: $f needs a library that is neither in the package nor on this system:" >&2
    env -u LD_LIBRARY_PATH ldd "$f" | grep 'not found' >&2; exit 1
  fi
done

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
