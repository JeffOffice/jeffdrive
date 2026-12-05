#!/usr/bin/env bash
# Makes JeffDrive-<version>-x86_64.AppImage from a finished build (it builds nothing and downloads nothing). The AppDir has the program,
# the Qt it was built with, and that Qt's plugins under usr/ (collected by collect-qt.sh, the same code the .deb uses, without
# linuxdeploy, whose "continuous" downloads are not pinned), the desktop entry, the icon, the docs (both license files, the manifest
# texts), and an AppRun that starts the program.
#
# The file is the AppImage runtime followed by a squashfs image of the AppDir, so two things must exist:
#   - mksquashfs (Debian and Ubuntu: the squashfs-tools package, version 4.6.1 on Debian 13), found on the PATH;
#   - the runtime, a file pinned by version and sha256 in packaging/linux/appimage-runtime.pin: it is looked for at
#     $JD_APPIMAGE_RUNTIME, else build/appimage-runtime/runtime-x86_64 in this checkout, and refused when its hash differs.
# Without either the script stops with a message saying which; JD_KEEP_APPDIR=<folder> keeps the finished AppDir there first.
#
#   packaging/linux/build-appimage.sh <build dir> <output dir>
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../.." && pwd)
[ $# -eq 2 ] || { echo "usage: build-appimage.sh <build dir> <output dir>" >&2; exit 2; }
build=$(cd "$1" && pwd)
out=$(mkdir -p "$2" && cd "$2" && pwd)
ver=$("$src/packaging/version.sh")
[ "$(uname -m)" = x86_64 ] || { echo "build-appimage: only x86_64 is made (this is $(uname -m))" >&2; exit 1; }
prog=$build/app/jeffdrive
[ -x "$prog" ] || { echo "build-appimage: $prog is not built" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# 1. The AppDir: what the install rules make (program, desktop entry, icon, docs) under usr/, then Qt.
cmake --install "$build" --prefix "$work/inst" > "$work/install.log" 2>&1 || { tail -n 5 "$work/install.log" >&2; exit 1; }
app=$work/JeffDrive.AppDir
usr=$app/usr
mkdir -p "$usr/bin" "$usr/lib" "$usr/plugins"
cp -a "$work/inst/share" "$usr/share"
install -m 0755 "$prog" "$usr/bin/jeffdrive"
strip --strip-unneeded "$usr/bin/jeffdrive"
install -Dm644 "$here/copyright" "$usr/share/doc/jeffdrive/copyright"
. "$here/collect-qt.sh"
collect_qt "$prog" "$usr" "$work"
find "$usr/lib" "$usr/plugins" -name '*.so*' -exec strip --strip-unneeded {} +

# 2. The files the AppImage format wants at the top: the desktop entry and icon, the icon again as .DirIcon, and AppRun.
install -m 0644 "$here/../com.jeffoffice.jeffdrive.desktop" "$app/com.jeffoffice.jeffdrive.desktop"
icon=$(sed -n 's/^Icon=//p' "$app/com.jeffoffice.jeffdrive.desktop")
install -m 0644 "$usr/share/icons/hicolor/256x256/apps/$icon.png" "$app/$icon.png"
ln -s "$icon.png" "$app/.DirIcon"
cat > "$app/AppRun" <<'RUN'
#!/bin/sh
here=$(dirname "$(readlink -f "$0")")
exec "$here/usr/bin/jeffdrive" "$@"
RUN
chmod 0755 "$app/AppRun"
find "$app" -type d -exec chmod 755 {} +
find "$app" -type f ! -perm -u+x -exec chmod 644 {} +
if [ -n "${JD_KEEP_APPDIR:-}" ]; then rm -rf "$JD_KEEP_APPDIR"; mkdir -p "$JD_KEEP_APPDIR"; cp -a "$app/." "$JD_KEEP_APPDIR/"; fi

# 3. The pinned runtime, and the squashfs tool.
. "$here/appimage-runtime.pin"
runtime=${JD_APPIMAGE_RUNTIME:-$src/build/appimage-runtime/runtime-x86_64}
# True when the file is exactly the pinned one (size and sha256).
pinned() { [ "$(stat -c %s "$1")" = "$RUNTIME_SIZE" ] && [ "$(sha256sum "$1" | cut -d' ' -f1)" = "$RUNTIME_SHA256" ]; }
if [ ! -f "$runtime" ] && [ "${JD_FETCH_RUNTIME:-}" = 1 ]; then   # (the one pinned URL, nothing else; checked before it is used)
  curl -fsSL --proto '=https' --tlsv1.2 --retry 3 -o "$work/runtime.part" "$RUNTIME_URL" || { echo "build-appimage: could not fetch $RUNTIME_URL" >&2; exit 1; }
  pinned "$work/runtime.part" || { echo "build-appimage: what $RUNTIME_URL gave is not the pinned runtime (size $RUNTIME_SIZE, sha256 $RUNTIME_SHA256)" >&2; exit 1; }
  mkdir -p "$(dirname "$runtime")"
  install -m 0644 "$work/runtime.part" "$runtime"
fi
if [ ! -f "$runtime" ]; then
  echo "build-appimage: the AppImage runtime is not at $runtime." >&2
  echo "  It is pinned in packaging/linux/appimage-runtime.pin: release $RUNTIME_VERSION, $RUNTIME_SIZE bytes, sha256 $RUNTIME_SHA256," >&2
  echo "  from $RUNTIME_URL. Nothing is downloaded unless JD_FETCH_RUNTIME=1." >&2
  exit 1
fi
pinned "$runtime" || { echo "build-appimage: $runtime is not the pinned runtime (size $RUNTIME_SIZE, sha256 $RUNTIME_SHA256)" >&2; exit 1; }
command -v mksquashfs > /dev/null 2>&1 || { echo "build-appimage: mksquashfs is not installed (Debian and Ubuntu: the squashfs-tools package)" >&2; exit 1; }

# 4. The image, and the runtime in front of it. (Zstandard is read by the pinned runtime; the files belong to root in the image.)
mksquashfs "$app" "$work/app.squashfs" -root-owned -noappend -no-progress -quiet -comp zstd -Xcompression-level 19 > "$work/mksquashfs.log" 2>&1 \
  || { tail -n 5 "$work/mksquashfs.log" >&2; exit 1; }
file=$out/JeffDrive-$ver-x86_64.AppImage
rm -f "$file"
cat "$runtime" "$work/app.squashfs" > "$file"
chmod 0755 "$file"
echo "build-appimage: $file ($(du -k "$file" | cut -f1) KB, $(find "$app" -type f | wc -l) files)"
