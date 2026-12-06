#!/bin/bash
# Checks a finished JeffDrive-<version>.dmg (packaging/macos/build-dmg.sh makes it) on a Mac, the way tools/check_installer_win.ps1 checks the
# Windows installer. Prints one line, "dmg: OK ..." or "dmg: FAILED; what is wrong" (exit status 1 when wrong).
#   tools/check_dmg.sh <JeffDrive-X.Y.Z.dmg>
# Environment: JD_QT_DIR (JeffDrive's Qt, the <...>/macos folder; only its offscreen platform plugin is used, see 9), JD_CHECK_WORK (a folder under
# /Users/Shared/jd-dev whose name starts with jd-; this script empties it, and removes it at the end), JD_EXPECT_ARCHS (optional: the architectures the
# bundle must have, "arm64" for example; without it any of arm64 and x86_64 is accepted, and the line says which). What it does, and never does:
#  1. mounts the image read-only and hidden (hdiutil attach -nobrowse -readonly -mountpoint <Work>/mnt: no window, no Finder, no desktop session
#     needed), looks at what is on it (JeffDrive.app and the link to /Applications, nothing else), copies the app to <Work>/app, and detaches;
#  2. verifies the copy: codesign --verify --deep --strict, and that the signature is the ad-hoc one (job 12 changes that expectation: SIGNING below);
#  3. reads Info.plist: identifier, name, version = packaging/version.sh, LSMinimumSystemVersion 13.0, LSUIElement true (menu bar only), the icon file,
#     and the copyright line = the About page's;
#  4. tools/macho_deps.py: every Mach-O file is on packaging/macos/allowed-libs.txt, loads only the system's libraries or the bundle's own (otool -L),
#     has only run paths inside the bundle, and needs no newer macOS than 13.0; lipo -archs is the same for all files;
#  5. no OpenSSL file in the bundle, and the OpenSSL inside the program is the version the manifest names, built by cmake/openssl.cmake (not Homebrew's);
#  6. the license files and every text the manifest names for macOS are byte-identical to the repository's, and nothing else is in Resources; every Mach-O
#     file has a part marked for macOS (packaging/macos/macho-owners.txt) whose texts are there;
#  7. starts the program ONLY with its settings kept apart: HOME and TMPDIR in <Work>, JP_SETTINGS_FOLDER, JD_DEMO_STATE=uptodate (the real drive is not
#     started: no network, no password-store call, so the login keychain is never asked), JD_QUIT_AFTER_MS, QT_QPA_PLATFORM=offscreen (no window or
#     menu bar item appears on anyone's desktop). It is never asked to start at sign-in. A second copy must hand over to the first and end 0, the first
#     must end 0, and the person's own ~/Library (Preferences, LaunchAgents, Application Support entries named Jeff*) must be as it was;
#  8. detaches and removes <Work> even when something above failed.
# (9. The package carries only the Cocoa platform plugin; the offscreen one is copied from Qt into the COPY (and signed ad hoc, as every file must be
#  to load on Apple silicon) only for the run in 7, after the checks above.)
# SIGNING (job 12 of installer-plan.md): the expectations of step 2 are the one place that changes when Developer ID signing arrives (spctl --assess, the
# stapled ticket, hardened runtime in codesign -dv).
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
dmg=${1:-}
start=$(date +%s)
bad=()
note() { bad+=("$*"); }
finish() {
  if [ ${#bad[@]} -eq 0 ]; then echo "dmg: OK $okText"; exit 0; fi
  local IFS=';'
  echo "dmg: FAILED; ${bad[*]}"
  exit 1
}
[ -f "$dmg" ] || { echo "dmg: FAILED; usage: tools/check_dmg.sh <JeffDrive-X.Y.Z.dmg>"; exit 1; }
dmg=$(cd "$(dirname "$dmg")" && pwd)/$(basename "$dmg")
[ "$(uname -s)" = Darwin ] || { echo "dmg: FAILED; this runs on a Mac"; exit 1; }
ver=$("$root/packaging/version.sh") || { echo "dmg: FAILED; packaging/version.sh failed"; exit 1; }
[ "$(basename "$dmg")" = "JeffDrive-$ver.dmg" ] || note "the file is named $(basename "$dmg"), not JeffDrive-$ver.dmg"

# A folder this script may empty: under /Users/Shared/jd-dev, named jd-..., and not a link.
work=${JD_CHECK_WORK:-/Users/Shared/jd-dev/jd-dmgcheck-$$}
case $work in /Users/Shared/jd-dev/jd-*) ;; *) echo "dmg: FAILED; JD_CHECK_WORK must be a folder /Users/Shared/jd-dev/jd-...: $work"; exit 1 ;; esac
case $work in *..*|*' '*) echo "dmg: FAILED; unsafe folder name $work"; exit 1 ;; esac
[ ! -L "$work" ] || { echo "dmg: FAILED; $work is a link"; exit 1; }
mnt=$work/mnt
attached=0
archs=
nmacho=
pids=()
cleanup() {
  local p
  for p in ${pids[@]+"${pids[@]}"}; do kill -0 "$p" 2> /dev/null && kill "$p" 2> /dev/null; done   # (only copies of the program this script started)
  if [ $attached = 1 ]; then hdiutil detach -quiet "$mnt" > /dev/null 2>&1 || hdiutil detach -quiet -force "$mnt" > /dev/null 2>&1; fi
  rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' INT TERM
# An image a killed earlier run left attached at this folder's own mount point (only that one) is detached first.
if mount | grep -q -F " on $mnt ("; then
  hdiutil detach -quiet "$mnt" > /dev/null 2>&1 || hdiutil detach -quiet -force "$mnt" > /dev/null 2>&1
fi
rm -rf "$work"
mkdir -p "$work/home" "$work/t" "$work/settings" "$work/app" "$mnt" || { echo "dmg: FAILED; cannot make $work"; exit 1; }

# what the person's own ~/Library holds that is ours (names, sizes, times), before and after the run of step 7
real_home=$HOME
snap() {
  local d
  for d in "$real_home/Library/Preferences" "$real_home/Library/LaunchAgents" "$real_home/Library/Application Support"; do
    [ -d "$d" ] && find "$d" -maxdepth 2 \( -iname '*jeff*' \) -exec stat -f '%N %z %m' {} + 2> /dev/null
  done | sort
}
before=$(snap)

pb() { /usr/libexec/PlistBuddy -c "Print :$1" "$plist" 2> /dev/null; }

main() {
  # ---- 1. mount, look, copy, detach
  if ! hdiutil attach -nobrowse -readonly -noautoopen -mountpoint "$mnt" "$dmg" > "$work/attach.log" 2>&1; then note "the image does not mount: $(tail -n 1 "$work/attach.log")"; return; fi
  attached=1
  local top
  top=$(ls -A "$mnt" | grep -v '^\.' | LC_ALL=C sort | tr '\n' ' ')
  [ "$top" = "Applications JeffDrive.app " ] || note "the image holds [$top], not Applications and JeffDrive.app"
  [ "$(readlink "$mnt/Applications")" = /Applications ] || note "Applications on the image is not a link to /Applications"
  [ -d "$mnt/JeffDrive.app" ] || { note "no JeffDrive.app on the image"; return; }
  ditto "$mnt/JeffDrive.app" "$work/app/JeffDrive.app" || { note "the app could not be copied off the image"; return; }
  # (the files' contents and the links' names; diff -r would follow the framework links in circles)
  [ "$(cd "$mnt/JeffDrive.app" && { find . -type f -exec shasum -a 256 {} + ; find . -type l -exec readlink -n {} \; -print ; } | sort)" = "$(cd "$work/app/JeffDrive.app" && { find . -type f -exec shasum -a 256 {} + ; find . -type l -exec readlink -n {} \; -print ; } | sort)" ] || note "the copy differs from the app on the image"
  hdiutil detach -quiet "$mnt" > /dev/null 2>&1 && attached=0
  local app=$work/app/JeffDrive.app
  local c=$app/Contents
  plist=$c/Info.plist

  # ---- 2. the signature
  codesign --verify --deep --strict "$app" > "$work/codesign.log" 2>&1 || note "codesign --verify --deep --strict fails: $(tail -n 1 "$work/codesign.log")"
  local sig
  sig=$(codesign -dv --verbose=2 "$app" 2>&1)
  printf '%s\n' "$sig" | grep -q '^Signature=adhoc' || note "the signature is not the ad-hoc one the beta ships with"
  printf '%s\n' "$sig" | grep -q '^Identifier=com.jeffoffice.jeffdrive$' || note "the code-signing identifier is not com.jeffoffice.jeffdrive"
  local f
  for f in "$c"/Frameworks/*.framework; do codesign --verify --strict "$f" > /dev/null 2>&1 || note "$(basename "$f") is not signed"; done
  while IFS= read -r f; do codesign --verify --strict "$f" > /dev/null 2>&1 || note "${f#"$c"/} is not signed"; done < <(find "$c/PlugIns" -type f -name '*.dylib')

  # ---- 3. Info.plist
  plutil -lint "$plist" > /dev/null 2>&1 || note "Info.plist is not a valid property list"
  local k want got
  for k in 'CFBundleIdentifier=com.jeffoffice.jeffdrive' 'CFBundleName=JeffDrive' 'CFBundleDisplayName=JeffDrive' 'CFBundleExecutable=JeffDrive' 'CFBundlePackageType=APPL' \
           "CFBundleShortVersionString=$ver" "CFBundleVersion=$ver" 'LSMinimumSystemVersion=13.0' 'LSUIElement=true' 'CFBundleIconFile=JeffDrive.icns' 'CFBundleInfoDictionaryVersion=6.0' 'NSHighResolutionCapable=true'; do
    want=${k#*=}; got=$(pb "${k%%=*}")
    [ "$got" = "$want" ] || note "Info.plist ${k%%=*} is '$got', not '$want'"
  done
  [ -x "$c/MacOS/JeffDrive" ] || note "Contents/MacOS/JeffDrive is missing or not executable"
  [ "$(head -c 4 "$c/Resources/JeffDrive.icns" 2> /dev/null)" = icns ] || note "Resources/JeffDrive.icns is missing or not an icns file"
  # the copyright line is the About page's (app/aboutpage.cpp), word for word
  want=$(python3 -I -c 'import re,sys; m = re.search(r"tr\(\"(Copyright \\u00A9 [^\"]*)\"\)", open(sys.argv[1], encoding="utf-8").read()); print(m.group(1).replace("\\u00A9", "©") if m else "")' "$root/app/aboutpage.cpp")
  [ -n "$want" ] || note "no copyright line found in app/aboutpage.cpp"
  [ "$(pb NSHumanReadableCopyright)" = "$want" ] || note "NSHumanReadableCopyright is not the About page's line"

  # ---- 4. every file: allowed, loads only the system's or the bundle's own, no newer macOS than 13.0, one architecture set
  local machoOut
  machoOut=$(python3 -I "$root/tools/macho_deps.py" "$app" --allow "$root/packaging/macos/allowed-libs.txt" --max-minos 13.0 2>&1)
  local line
  while IFS= read -r line; do case $line in problem:*) note "${line#problem: }" ;; esac; done <<< "$machoOut"
  local macho
  macho=$(printf '%s\n' "$machoOut" | tail -n 1)
  archs=$(printf '%s\n' "$macho" | sed -n 's/.*archs \([^ ,]*[^ ]*\), newest.*/\1/p')
  nmacho=$(printf '%s\n' "$macho" | sed -n 's/^macho: \([0-9]*\) files.*/\1/p')
  [ -n "$archs" ] || note "tools/macho_deps.py printed no summary"
  if [ -n "${JD_EXPECT_ARCHS:-}" ]; then [ "$archs" = "$JD_EXPECT_ARCHS" ] || note "the bundle has architectures $archs, not $JD_EXPECT_ARCHS"; fi
  case $archs in arm64|x86_64|arm64,x86_64) ;; *) note "unexpected architectures: $archs" ;; esac
  [ "$(lipo -archs "$c/MacOS/JeffDrive" 2> /dev/null | tr ' ' ',')" = "$archs" ] || note "the program's architectures differ from the bundle's"

  # ---- 5. OpenSSL: none as a file, and the one inside the program is the manifest's
  [ -z "$(find "$app" \( -iname 'libssl*' -o -iname 'libcrypto*' \) | head -n 1)" ] || note "an OpenSSL library file is in the bundle (it is linked into the program)"
  local manifest=$root/resources/licenses/manifest.json ssl
  ssl=$(python3 -I "$root/tools/manifest_texts.py" "$manifest" --version openssl)
  strings -a "$c/MacOS/JeffDrive" > "$work/strings.txt"
  grep -q -F "OpenSSL $ssl " "$work/strings.txt" || note "the program does not carry OpenSSL $ssl, the manifest's version"
  # (the OpenSSL is the copy cmake/openssl.cmake builds: its folder is /etc/ssl; Homebrew's names its own, and a program linked with it says macOS 13 itself
  # while its objects need a newer system, so this is how a finished image shows it)
  grep -q "OPENSSLDIR: \"/etc/ssl\"" "$work/strings.txt" || note "the program's OpenSSL does not name /etc/ssl as its folder (not the copy cmake/openssl.cmake builds)"
  ! grep -q -F "/opt/homebrew" "$work/strings.txt" || note "the program names a Homebrew path (linked with a Homebrew library)"
  # (trust is the Mac's own, through Apple SecTrust: the program calls the system's evaluation and links the Security framework. OpenSSL's own copy of the
  # name /etc/ssl/cert.pem is in every program that has it, so that name says nothing; no certificate file is configured, see cmake/libcurl.cmake)
  nm -u "$c/MacOS/JeffDrive" 2> /dev/null | grep -q -F "_SecTrustEvaluateWithError" || note "the program does not call SecTrustEvaluateWithError (Apple SecTrust is not built in)"
  otool -L "$c/MacOS/JeffDrive" 2> /dev/null | grep -q "/System/Library/Frameworks/Security.framework/" || note "the program does not link the Security framework (Apple SecTrust is not built in)"

  # ---- 6. license files and texts
  local r=$c/Resources
  for f in LICENSE ADDITIONAL-TERMS.md; do cmp -s "$r/$f" "$root/$f" || note "$f differs from the repository's or is missing"; done
  cmp -s "$r/licenses/manifest.json" "$manifest" || note "licenses/manifest.json differs or is missing"
  local texts t
  texts=$(python3 -I "$root/tools/manifest_texts.py" "$manifest" macos)
  [ -n "$texts" ] || note "no license texts in the manifest"
  while IFS= read -r t; do [ -z "$t" ] || cmp -s "$r/licenses/$t" "$root/resources/licenses/$t" || note "license text $t differs or is missing"; done <<< "$texts"
  # every Mach-O file in the bundle has a part of the manifest marked for macOS (packaging/macos/macho-owners.txt names it), and that part's texts are in Resources
  local ownerOut nowned=0
  while IFS= read -r f; do
    file -b "$f" | grep -q 'Mach-O' || continue
    nowned=$((nowned + 1))
    if ownerOut=$(python3 -I "$root/tools/manifest_texts.py" "$manifest" macos --owners "$root/packaging/macos/macho-owners.txt" "${f#"$c"/}" 2>&1); then
      while IFS= read -r t; do [ -z "$t" ] || [ -f "$r/licenses/$t" ] || note "${f#"$c"/} is covered by $t, which is not in Resources/licenses"; done <<< "$ownerOut"
    else
      note "${ownerOut#manifest_texts: }"
    fi
  done < <(find "$c" -type f | LC_ALL=C sort)
  [ "$nowned" -ge 14 ] || note "only $nowned Mach-O files were found to check against the manifest (14 expected)"
  [ "$(shasum -a 256 "$r/licenses/QT-NOTICE.txt" 2> /dev/null | cut -d' ' -f1)" = 649181886ace8dad211acb839f243f60fe9e89d60378d39bc6ffd8ad1667b54b ] || note "licenses/QT-NOTICE.txt is not the approved text"
  for f in "$r"/licenses/*; do
    t=$(basename "$f")
    [ "$t" = manifest.json ] || printf '%s\n' "$texts" | grep -qx -F "$t" || note "licenses/$t is named by no manifest component"
  done
  for f in "$r"/*; do
    t=$(basename "$f")
    case $t in JeffDrive.icns|LICENSE|ADDITIONAL-TERMS.md|licenses) ;; *) note "Resources/$t is not expected" ;; esac
  done

  # ---- 7. the program starts and ends cleanly, offscreen, with everything kept apart
  [ -n "${JD_QT_DIR:-}" ] && [ -f "$JD_QT_DIR/plugins/platforms/libqoffscreen.dylib" ] || { note "Qt's offscreen platform plugin was not found (set JD_QT_DIR to JeffDrive's Qt, the macos folder)"; return; }
  local off=$c/PlugIns/platforms/libqoffscreen.dylib
  cp "$JD_QT_DIR/plugins/platforms/libqoffscreen.dylib" "$off"
  case $archs in *,*) ;; *) lipo "$off" -thin "$archs" -output "$off.thin" 2> /dev/null && mv "$off.thin" "$off" ;; esac
  codesign --force --sign - "$off" > /dev/null 2>&1 || { note "the offscreen plugin could not be signed ad hoc"; return; }
  local exe=$c/MacOS/JeffDrive
  local -a envv=(env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin LANG=en_US.UTF-8 "HOME=$work/home" "CFFIXED_USER_HOME=$work/home" "TMPDIR=$work/t/" "JP_SETTINGS_FOLDER=$work/settings"
                 JD_DEMO_STATE=uptodate JD_QUIT_AFTER_MS=8000 QT_QPA_PLATFORM=offscreen)
  "${envv[@]}" "$exe" > "$work/out1.log" 2>&1 &
  local first=$!
  pids+=("$first")
  local i seen=0
  for i in $(seq 100); do
    if [ -n "$(find "$work/t" -type s 2> /dev/null | head -n 1)" ]; then seen=1; break; fi   # (the socket: the program's style sheet pictures are files of the same name pattern)
    kill -0 "$first" 2> /dev/null || break
    sleep 0.2
  done
  if [ $seen -ne 1 ]; then
    note "the single-instance socket never appeared: $(tail -n 3 "$work/out1.log" | tr '\n' ' ')"
  else
    "${envv[@]}" "$exe" > "$work/out2.log" 2>&1 &
    local second=$!
    pids+=("$second")
    for i in $(seq 150); do kill -0 "$second" 2> /dev/null || break; sleep 0.2; done
    if kill -0 "$second" 2> /dev/null; then kill "$second" 2> /dev/null; note "a second copy did not hand over and end"
    else wait "$second"; [ $? -eq 0 ] || note "the second copy ended with an error"; fi
    kill -0 "$first" 2> /dev/null || note "the first copy ended before it was asked to"
  fi
  for i in $(seq 300); do kill -0 "$first" 2> /dev/null || break; sleep 0.2; done
  if kill -0 "$first" 2> /dev/null; then kill "$first" 2> /dev/null; note "the program did not end by JD_QUIT_AFTER_MS"
  else wait "$first"; local code=$?; [ $code -eq 0 ] || note "the program ended with $code: $(tail -n 3 "$work/out1.log" | tr '\n' ' ')"; fi
  [ -z "$(find "$work/t" -type s 2> /dev/null | head -n 1)" ] || note "the single-instance socket is still there after the program ended"
  [ -n "$(find "$work/settings" -type f \( -name '*.ini' -o -name '*.conf' \) 2> /dev/null | head -n 1)" ] || note "the program wrote no settings file in the folder it was given (it may have used the real ones)"
  [ -z "$(find "$work/home" -type f 2> /dev/null | head -n 1)" ] || note "the program wrote files in its made-up home: $(cd "$work/home" && find . -type f | head -n 3 | tr '\n' ' ')"
  [ "$(snap)" = "$before" ] || note "the person's own ~/Library changed while the program ran (Preferences, LaunchAgents, or Application Support entries named Jeff*)"
}

main
size=$(( ($(stat -f %z "$dmg") + 524288) / 1048576 ))
okText="$(basename "$dmg") ($size MB, ${nmacho:-?} Mach-O files, architectures ${archs:-?}): mounted read-only, signature verified (ad hoc), Info.plist as decided (menu bar only, macOS 13.0), only allowed libraries and no path outside the bundle or system, license texts identical, program started offscreen and handed over to its first copy and ended 0, nothing of the person's touched, in $(( $(date +%s) - start )) s"
finish
