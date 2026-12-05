#!/usr/bin/env bash
# The one place that collects Qt for a JeffDrive package, sourced by build-deb.sh and build-appimage.sh (so the library and plugin lists
# exist once). Not run by itself.
#
#   collect_qt <program built by cmake> <root> <work dir>
#
# <root> already holds bin/jeffdrive (a copy of the program, which this rewrites). It gets lib/ (the libraries from the program's Qt folder
# that the program and the plugins load, and those they load in turn), plugins/ (the chosen Qt plugins), bin/qt.conf, and the run path
# $ORIGIN/../lib. Everything that comes from the system is left alone (the package's Depends, or the AppImage's host). Needs ldd, readelf,
# python3. Exits the caller with a message when something is missing.

collect_qt() {
local prog=$1 opt=$2 work=$3 qtcore qtlib qtroot qtplug rp p f
# Where this build's Qt is (the folder libQt6Core comes from).
qtcore=$(ldd "$prog" | awk '/libQt6Core\.so/ {print $3}')
[ -n "$qtcore" ] || { echo "collect-qt: the program does not load Qt" >&2; exit 1; }
qtlib=$(dirname "$(readlink -f "$qtcore")")
qtroot=$(dirname "$qtlib")
qtplug=$qtroot/plugins
[ -d "$qtplug" ] || { echo "collect-qt: no plugins folder at $qtplug" >&2; exit 1; }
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
[ "$rp" = '$ORIGIN/../lib' ] || { echo "collect-qt: the run path is '$rp'" >&2; exit 1; }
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
  [ -f "$qtplug/$p" ] || { echo "collect-qt: this Qt has no plugin $p" >&2; exit 1; }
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
    echo "collect-qt: $f needs a library that is neither in the package nor on this system:" >&2
    env -u LD_LIBRARY_PATH ldd "$f" | grep 'not found' >&2; exit 1
  fi
done
}
