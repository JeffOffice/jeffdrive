#!/bin/bash
# Makes JeffDrive-<version>.dmg from a finished build folder (it builds nothing; modeled on packaging/windows/build-installer.ps1 and JeffOffice's
# macOS packaging step).
#   packaging/macos/build-dmg.sh <build dir> <output dir>
# Run on a Mac. Qt is the folder JD_QT_DIR names (<...>/6.8.3/macos), at the version in packaging/windows/qt-version.txt (the one place JeffDrive's Qt
# version is written): JeffDrive's own, never another Qt that happens to be on the machine. JD_QT_TRIAL=1 lets another version through for a trial
# run (the last line then says so); the build job never sets it. The script
#  1. copies <build>/app/JeffDrive.app to <out>/stage, with only the plugins of packaging/macos/allowed-libs.txt, and lets macdeployqt add the Qt
#     libraries they and the program load (no other plugin is deployed),
#  2. takes the build machine's run paths out, copies the license files and the texts the About page's manifest names for macOS into
#     Contents/Resources, and checks that the OpenSSL linked into the program is the version the manifest names,
#  3. signs the bundle (AD-HOC: see SIGNING below),
#  4. runs tools/macho_deps.py: every program and library is on the allowlist, loads only the system's libraries or the bundle's own, and needs
#     no newer macOS than the Info.plist says,
#  5. makes <out>/JeffDrive-<version>.dmg with hdiutil (the app and a link to /Applications; no Finder, no window layout).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../.." && pwd)
[ $# -eq 2 ] || { echo "usage: build-dmg.sh <build dir> <output dir>" >&2; exit 2; }
fail() { echo "build-dmg: FAILED; $*" >&2; exit 1; }
build=$(cd "$1" && pwd)
out=$(mkdir -p "$2" && cd "$2" && pwd)
ver=$("$src/packaging/version.sh")
[ "$(uname -s)" = Darwin ] || fail "this runs on a Mac"

# Qt: JeffDrive's own, at the version the project expects.
qtv=$(tr -d ' \r\n' < "$src/packaging/windows/qt-version.txt")
qt=${JD_QT_DIR:-}
[ -n "$qt" ] || fail "Qt $qtv is not given: set JD_QT_DIR to its macos folder (for example /Users/Shared/jd-qt/$qtv/macos)"
[ -x "$qt/bin/macdeployqt" ] && [ -d "$qt/lib/QtCore.framework" ] || fail "Qt $qtv was not found at $qt (no bin/macdeployqt or lib/QtCore.framework)"
qtfound=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$qt/lib/QtCore.framework/Resources/Info.plist")
trial=""
if [ "$qtfound" != "$qtv" ]; then
  if [ "${JD_QT_TRIAL:-}" = 1 ]; then trial=" (TRIAL: Qt $qtv is expected)"; else fail "$qt is Qt $qtfound, not Qt $qtv"; fi
fi
grep -q "^Qt6_DIR:PATH=$qt/" "$build/CMakeCache.txt" || fail "the build was not made with the Qt in $qt (CMakeCache.txt names another Qt6_DIR)"
app=$build/app/JeffDrive.app
[ -x "$app/Contents/MacOS/JeffDrive" ] || fail "$app was not built"
plist=$app/Contents/Info.plist
minsys=$(/usr/libexec/PlistBuddy -c 'Print :LSMinimumSystemVersion' "$plist")

stage=$out/stage
work=$out/work
rm -rf "$stage" "$work"
mkdir -p "$stage" "$work"
dmg=$out/JeffDrive-$ver.dmg
rm -f "$dmg"

# (install_name_tool warns that it breaks a signature: every file is signed again in step 3, so only its failures matter)
inst() { install_name_tool "$@" 2>> "$work/install_name_tool.log" || fail "install_name_tool $* failed: $(tail -n 2 "$work/install_name_tool.log")"; }

# 1. the bundle: the program, the allowed plugins, and what macdeployqt adds for them (it reads each as an -executable, which also gives it its
# run path; -no-plugins keeps it from adding the plugins of its own choice).
ditto "$app" "$stage/JeffDrive.app"
c=$stage/JeffDrive.app/Contents
exargs=()
while IFS= read -r line; do
  case $line in PlugIns/*) ;; *) continue ;; esac
  [ -f "$qt/plugins/${line#PlugIns/}" ] || fail "$line (packaging/macos/allowed-libs.txt) is not in Qt's plugins folder $qt/plugins"
  mkdir -p "$c/$(dirname "$line")"
  cp "$qt/plugins/${line#PlugIns/}" "$c/$line"
  exargs+=("-executable=$c/$line")
done < <(sed -e 's/#.*//' -e 's/[[:space:]]*$//' -e '/^$/d' "$here/allowed-libs.txt")
"$qt/bin/macdeployqt" "$stage/JeffDrive.app" -no-plugins "${exargs[@]}" > "$work/macdeployqt.log" 2>&1 || { tail -n 8 "$work/macdeployqt.log" >&2; fail "macdeployqt failed"; }
# (the build folder's and Qt's own run paths are of no use on another Mac: only the @ ones stay)
while IFS= read -r f; do
  while IFS= read -r rp; do
    case $rp in @*) ;; *) inst -delete_rpath "$rp" "$f" ;; esac
  done < <(otool -l "$f" | awk '$1 == "cmd" { c = $2 } c == "LC_RPATH" && $1 == "path" { print $2 }')
done < <(find "$c" -type f \( -name '*.dylib' -o -path '*/MacOS/*' -o -path '*.framework/Versions/A/Qt*' \) ! -name '*.plist')

# Qt's libraries are universal (arm64 and x86_64) and the program is built for one processor, so every other file is cut down to the program's:
# one architecture in the whole bundle, half the size. (A universal build would need the program, libcurl, libsodium, and OpenSSL built for both
# processors and joined with lipo; then this step finds nothing to cut.) A plugin's install name is the staging folder's path: made relative.
main_archs=$(lipo -archs "$c/MacOS/JeffDrive")
while IFS= read -r f; do
  a=$(lipo -archs "$f" 2>/dev/null) || continue   # (not a Mach-O file)
  case $f in */PlugIns/*) inst -id "@rpath/$(basename "$f")" "$f" ;; esac
  case $main_archs in *" "*) continue ;; esac
  [ "$a" = "$main_archs" ] && continue
  lipo "$f" -thin "$main_archs" -output "$f.thin" && mv "$f.thin" "$f" || fail "$f has no $main_archs part"
done < <(find "$c/Frameworks" "$c/PlugIns" -type f)

# 2. the license files and texts (Resources/LICENSE, Resources/ADDITIONAL-TERMS.md, Resources/licenses/<texts the manifest names for macOS> and the manifest).
manifest=$src/resources/licenses/manifest.json
r=$c/Resources
mkdir -p "$r/licenses"
cp "$src/LICENSE" "$src/ADDITIONAL-TERMS.md" "$r/"
while IFS= read -r t; do
  [ -f "$src/resources/licenses/$t" ] || fail "the manifest names $t, which is not in resources/licenses"
  cp "$src/resources/licenses/$t" "$r/licenses/"
done < <(python3 -I "$src/tools/manifest_texts.py" "$manifest" macos)
cp "$manifest" "$r/licenses/"
# The OpenSSL in the program is the one the manifest says (its text and version are shipped for macOS).
want=$(python3 -I "$src/tools/manifest_texts.py" "$manifest" --version openssl)
strings -a "$c/MacOS/JeffDrive" > "$work/strings.txt"   # (a file, not a pipe into grep -q: that ends the pipe early and pipefail calls it a failure)
grep -q -F "OpenSSL $want " "$work/strings.txt" || fail "the program does not carry OpenSSL $want, the version resources/licenses/manifest.json names (cmake/openssl.cmake builds it: update JD_OPENSSL_VERSION, its SHA-256, the manifest, its text, and the notice together)"
# ... and it is the one cmake/openssl.cmake builds from source for the deployment target, never the machine's own (Homebrew's objects need the
# newer system they were built on, which the finished program does not show: only its libraries do).
grep -q "^JD_OPENSSL_SYSTEM:BOOL=OFF$" "$build/CMakeCache.txt" || fail "the build used the machine's own OpenSSL (JD_OPENSSL_SYSTEM): such a program is never packaged"
grep -Eq "^OPENSSL_ROOT_DIR:PATH=.*/openssl-$want-[a-z0-9_]+-macos[0-9.]+$" "$build/CMakeCache.txt" || fail "the build's OPENSSL_ROOT_DIR is not the copy cmake/openssl.cmake builds (openssl-$want-<arch>-macos<target>)"
grep -q "OPENSSLDIR: \"/etc/ssl\"" "$work/strings.txt" || fail "the program's OpenSSL does not name /etc/ssl as its folder (a copy not made by cmake/openssl.cmake)"
! grep -q -F "/opt/homebrew" "$work/strings.txt" || fail "the program names a Homebrew path (it was linked with a Homebrew library)"

# 3. SIGNING (job 12 of installer-plan.md): the ONE place. Today every file is signed ad hoc ("-"), inside out: each plugin, then each framework as
# a bundle, then the app (the app's seal covers the files in Resources). That order, not "codesign --deep" (which Apple deprecates for signing and
# which gives every nested file the app's options), is what Developer ID signing and notarization need, so job 12 changes only the identity here and
# adds, for each codesign call: --options runtime --timestamp (hardened runtime) and, for the app, its entitlements; after the dmg is made it signs the
# dmg too, then runs notarytool submit --wait and stapler staple. An ad-hoc app opens on Apple silicon but Gatekeeper asks the person to allow it once,
# and a later build is a different identity to the Keychain.
sign() { codesign --force --sign - "$@" > /dev/null 2>&1 || fail "codesign failed on $*"; }
while IFS= read -r f; do sign "$f"; done < <(find "$c/PlugIns" -type f -name '*.dylib')
for fw in "$c"/Frameworks/*.framework; do [ -d "$fw" ] && sign "$fw"; done
sign "$stage/JeffDrive.app"

# 4. every static library that went into the program (found in the build folder and in the OpenSSL copy) is made for no newer macOS than the
# Info.plist says, and every file in the bundle is allowed, loads only the system's or the bundle's own libraries, and needs no newer macOS than the Info.plist says.
openssl_root=$(sed -n 's/^OPENSSL_ROOT_DIR:PATH=//p' "$build/CMakeCache.txt")
find "$build" "$openssl_root/lib" -name '*.a' > "$work/archives.txt"
[ "$(wc -l < "$work/archives.txt")" -ge 4 ] || fail "found fewer than four static libraries (libcurl, libsodium, libssl, libcrypto) in the build"
xargs python3 -I "$src/tools/macho_deps.py" --max-minos "$minsys" --archives < "$work/archives.txt" > "$work/archives.log" || { cat "$work/archives.log" >&2; fail "a static library in the program needs a newer macOS than $minsys"; }
python3 -I "$src/tools/macho_deps.py" "$stage/JeffDrive.app" --allow "$here/allowed-libs.txt" --max-minos "$minsys" > "$work/macho.log" || { cat "$work/macho.log" >&2; fail "the bundle fails tools/macho_deps.py"; }
archs=$(tail -n 1 "$work/macho.log")
codesign --verify --deep --strict "$stage/JeffDrive.app" || fail "the signature does not verify"

# 5. the disk image: the app and the link people drag it onto.
mkdir "$work/root"
ditto "$stage/JeffDrive.app" "$work/root/JeffDrive.app"
ln -s /Applications "$work/root/Applications"
# (hdiutil now and then answers "Resource busy"; a few tries a little apart get past it. ULMO is LZMA, readable on macOS 10.15 and later.)
for try in 1 2 3 4 5; do
  hdiutil create -quiet -volname "JeffDrive" -srcfolder "$work/root" -ov -format ULMO "$dmg" && break
  [ "$try" = 5 ] && fail "hdiutil create failed five times"
  sleep 10
done
[ -s "$dmg" ] || fail "$dmg was not made"
mb=$(( ($(stat -f %z "$dmg") + 524288) / 1048576 ))
nfiles=$(find "$stage/JeffDrive.app" -type f | wc -l | tr -d ' ')
echo "dmg: $dmg ($mb MB), bundle: $(du -sm "$stage/JeffDrive.app" | cut -f1) MB in $nfiles files; $archs; Qt $qtfound$trial"
