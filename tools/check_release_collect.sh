#!/bin/sh
# Proves packaging/release/collect.sh (the release workflow's decisions) with fake files; builds nothing, touches nothing but a temporary
# folder, needs no network. Accepts a correct set; refuses a tag that does not match the version, a file named for another version, an
# empty set, and the other cases listed below; SHA256SUMS verifies with sha256sum -c; a dry run writes only inside its output folder.
# JD_COLLECT=<script> runs the cases against another copy of collect.sh (a copy that sits in a tree with packaging/version.sh and
# CMakeLists.txt, as the real one does); tools/check_release_collect.sh --mutants shows that every refusal case fails without its check.
# Prints one line, "release-collect: OK ..." or "release-collect: FAILED; ..."; exit status 1 when wrong.
# Usage: tools/check_release_collect.sh [--mutants]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
C=${JD_COLLECT:-$root/packaging/release/collect.sh}
W=$(mktemp -d) || exit 1
trap 'rm -rf "$W"' EXIT

if [ "${1:-}" = "--mutants" ]; then
  # One copy of the script per refusal, with that refusal's `refuse` call turned into `true`; each must make the cases fail.
  bad=0
  for m in "does not match the version" "is not of the form" "carries another version" "no files in" "is empty" "is not a file a release may carry" \
           "no jeffdrive_" "no JeffDrive-" "no Windows installer" "appears twice" "no release title" "no release notes" "is not an empty folder" \
           "does not verify in" "is not listed in SHA256SUMS" "lists a file that is not there" "has a character other" "holds a link"; do
    d=$W/mut; rm -rf "$d"; mkdir -p "$d/packaging/release"
    cp "$root/packaging/version.sh" "$d/packaging/"; cp "$root/CMakeLists.txt" "$d/"
    awk -v m="$m" 'index($0, m) { sub(/refuse "[^"]*"/, "true") } { print }' "$root/packaging/release/collect.sh" > "$d/packaging/release/collect.sh"
    if cmp -s "$root/packaging/release/collect.sh" "$d/packaging/release/collect.sh"; then echo "mutant '$m': no such check in collect.sh"; bad=1; continue; fi
    r=$(JD_COLLECT=$d/packaging/release/collect.sh sh "$0" 2>&1 | grep '^release-collect: FAILED' | head -n 1)
    case $r in "release-collect: FAILED"*) echo "red without the check '$m': ${r#release-collect: FAILED; }" | cut -c1-150 ;;
               *) echo "STILL GREEN without the check '$m'"; bad=1 ;; esac
  done
  [ $bad -eq 0 ]; exit $?
fi

ver=$("$root/packaging/version.sh") || { echo "release-collect: FAILED; packaging/version.sh failed"; exit 1; }
other=$(echo "$ver" | awk -F. '{ printf "%d.%d.%d", $1, $2, $3 + 1 }')
cases=0
bad=""
fail() { bad="$bad; $*"; }

# A good input folder the way download-artifact lays it out: one folder per artifact.
mkset() {
  rm -rf "$W/in"; mkdir -p "$W/in/jeffdrive-deb" "$W/in/jeffdrive-appimage" "$W/in/jeffdrive-windows-installer"
  echo "fake deb" > "$W/in/jeffdrive-deb/jeffdrive_${ver}_amd64.deb"
  echo "fake appimage" > "$W/in/jeffdrive-appimage/JeffDrive-${ver}-x86_64.AppImage"
  echo "fake installer" > "$W/in/jeffdrive-windows-installer/JeffDrive-${ver}-Setup.exe"
}
# run <name> <expect: ok|refused> <message fragment on refusal> args...   (runs in an empty folder of its own)
run() {
  name=$1; want=$2; frag=$3; shift 3
  cases=$((cases + 1))
  rm -rf "$W/cwd" "$W/out"; mkdir "$W/cwd"
  got=$(cd "$W/cwd" && sh "$C" "$@" 2>&1); code=$?
  if [ "$want" = ok ]; then [ $code -eq 0 ] || fail "$name: expected success, got: $(echo "$got" | tail -n 1)"
  else
    [ $code -ne 0 ] || { fail "$name: expected a refusal, but it succeeded"; return; }
    case $got in *"$frag"*) ;; *) fail "$name: refused for another reason: $(echo "$got" | tail -n 1)" ;; esac
    [ ! -s "$W/out/SHA256SUMS" ] || fail "$name: refused but left a SHA256SUMS"
  fi
  LAST=$got
}

mkset
run "good set" ok "" --tag "v$ver" --in "$W/in" --out "$W/out" --title T --notes-file /dev/null --dry
printf 'x\n' > "$W/notes.md"
run "good set, publishing" ok "" --tag "v$ver" --in "$W/in" --out "$W/out" --title T --notes-file "$W/notes.md" --prerelease true
for n in "collect: files to publish as release v$ver" "jeffdrive_${ver}_amd64.deb" "JeffDrive-${ver}-x86_64.AppImage" "JeffDrive-${ver}-Setup.exe" "SHA256SUMS" "release title: T" "release notes:"; do
  case $LAST in *"$n"*) ;; *) fail "publishing list does not show '$n'" ;; esac
done
# SHA256SUMS: verifies with sha256sum -c, names exactly the files, and changes when a file changes.
rm -rf "$W/keep"; cp -r "$W/out" "$W/keep"
(cd "$W/out" && sha256sum -c SHA256SUMS > /dev/null 2>&1) || fail "SHA256SUMS does not verify with sha256sum -c"
[ "$(wc -l < "$W/out/SHA256SUMS")" -eq 3 ] || fail "SHA256SUMS should list the 3 files"
cases=$((cases + 1))
echo tampered >> "$W/out/jeffdrive_${ver}_amd64.deb"
(cd "$W/out" && sha256sum -c SHA256SUMS > /dev/null 2>&1) && fail "SHA256SUMS still verifies after a file changed"
rm -rf "$W/out"; cp -r "$W/keep" "$W/out"
run "verify good" ok "" --verify "$W/keep" --tag "v$ver"
rm -rf "$W/out"; cp -r "$W/keep" "$W/out"
echo more >> "$W/out/jeffdrive_${ver}_amd64.deb"
cases=$((cases + 1)); got=$(sh "$C" --verify "$W/out" --tag "v$ver" 2>&1) && fail "verify accepted a changed file"
case $got in *"does not verify in"*) ;; *) fail "verify: refused for another reason: $got" ;; esac
rm -rf "$W/out"; sh "$C" --tag "v$ver" --in "$W/in" --out "$W/out" --dry > /dev/null 2>&1
echo extra > "$W/out/extra.txt"
cases=$((cases + 1)); got=$(sh "$C" --verify "$W/out" --tag "v$ver" 2>&1) && fail "verify accepted an extra file"
case $got in *"is not a file a release may carry"*) ;; *) fail "verify extra: refused for another reason: $got" ;; esac
rm -f "$W/out/extra.txt"; sed -i '$d' "$W/out/SHA256SUMS"
cases=$((cases + 1)); got=$(sh "$C" --verify "$W/out" --tag "v$ver" 2>&1) && fail "verify accepted a SHA256SUMS missing a file"
case $got in *"is not listed in SHA256SUMS"*) ;; *) fail "verify unlisted: refused for another reason: $got" ;; esac
cp "$W/keep/SHA256SUMS" "$W/out/SHA256SUMS"; head -n 1 "$W/keep/SHA256SUMS" >> "$W/out/SHA256SUMS"
cases=$((cases + 1)); got=$(sh "$C" --verify "$W/out" --tag "v$ver" 2>&1) && fail "verify accepted a SHA256SUMS that lists a file twice"
case $got in *"lists a file that is not there"*) ;; *) fail "verify twice: refused for another reason: $got" ;; esac

# The tag.
mkset
run "tag of another version" refused "does not match the version" --tag "v$other" --in "$W/in" --out "$W/out" --dry
run "tag without v" refused "is not of the form" --tag "$ver" --in "$W/in" --out "$W/out" --dry
run "tag with a suffix" refused "is not of the form" --tag "v$ver-beta1" --in "$W/in" --out "$W/out" --dry
# The names.
mkset; echo x > "$W/in/jeffdrive-deb/jeffdrive_${other}_amd64.deb"
run "a deb of another version" refused "carries another version" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
mkset; echo x > "$W/in/jeffdrive-appimage/JeffDrive-${other}-x86_64.AppImage"
run "an AppImage of another version" refused "carries another version" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
mkset; mkdir "$W/in/jeffdrive-macos-dmg"; echo "fake image" > "$W/in/jeffdrive-macos-dmg/JeffDrive-${ver}.dmg"
run "a macOS disk image is accepted" ok "" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
case $LAST in *"JeffDrive-${ver}.dmg"*) ;; *) fail "the list does not show the disk image" ;; esac
mkset; mkdir "$W/in/jeffdrive-macos-dmg"; echo x > "$W/in/jeffdrive-macos-dmg/JeffDrive-${other}.dmg"
run "a disk image of another version" refused "carries another version" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
mkset; echo x > "$W/in/jeffdrive-windows-installer/JeffDrive-${other}-Setup.exe"
run "an installer of another version" refused "carries another version" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
mkset; mv "$W/in/jeffdrive-deb/jeffdrive_${ver}_amd64.deb" "$W/in/jeffdrive-deb/jeffdrive_${ver}0_amd64.deb"
run "a version that only starts like the tag's" refused "carries another version" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
mkset; echo x > "$W/in/jeffdrive-deb/notes.txt"
run "a file a release may not carry" refused "is not a file a release may carry" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
mkset; rm "$W/in/jeffdrive-appimage/"*
run "no AppImage" refused "no JeffDrive-" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
mkset; rm "$W/in/jeffdrive-windows-installer/"*
run "no installer" refused "no Windows installer" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
mkset; rm "$W/in/jeffdrive-deb/"*
run "no deb" refused "no jeffdrive_" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
mkset; : > "$W/in/jeffdrive-deb/jeffdrive_${ver}_amd64.deb"
run "an empty file" refused "is empty" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
mkset; echo x > "$W/in/jeffdrive-appimage/jeffdrive_${ver}_amd64.deb"
run "the same name twice" refused "appears twice" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
mkset; ln -s /etc/hostname "$W/in/jeffdrive-deb/link.deb"
run "a link" refused "holds a link" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
mkset; echo x > "$W/in/jeffdrive-deb/has space.deb"
run "an odd name" refused "has a character other" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
# The empty set.
rm -rf "$W/in"; mkdir "$W/in"
run "an empty folder" refused "no files in" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
rm -rf "$W/in"; mkdir -p "$W/in/jeffdrive-deb" "$W/in/jeffdrive-appimage" "$W/in/jeffdrive-windows-installer"
run "folders without files" refused "no files in" --tag "v$ver" --in "$W/in" --out "$W/out" --dry
# Title and notes: needed to publish, not to dry-run.
mkset; : > "$W/blank.md"; printf ' \n\n' > "$W/blank.md"
run "publishing without a title" refused "no release title" --tag "v$ver" --in "$W/in" --out "$W/out" --notes-file "$W/notes.md"
run "publishing with blank notes" refused "no release notes" --tag "v$ver" --in "$W/in" --out "$W/out" --title T --notes-file "$W/blank.md"
# An output folder that already holds something.
mkset; mkdir -p "$W/out"; echo x > "$W/out/old"
cases=$((cases + 1)); got=$(cd "$W/cwd" 2>/dev/null || cd "$W"; sh "$C" --tag "v$ver" --in "$W/in" --out "$W/out" --dry 2>&1) && fail "a non-empty output folder was accepted"
case $got in *"is not an empty folder"*) ;; *) fail "output folder: refused for another reason: $got" ;; esac
rm -rf "$W/out"

# A dry run writes nothing outside its output folder: not in the input, not in the working folder, not in the repository.
mkset; rm -rf "$W/cwd" "$W/out"; mkdir "$W/cwd"
snap() { (find "$W/in" "$W/cwd" "$root" -path "$root/.git" -prune -o -path "$root/build" -prune -o -exec stat -c '%n %s %Y' {} + 2>/dev/null; true) | LC_ALL=C sort | sha256sum; }
before=$(snap)
(cd "$W/cwd" && sh "$C" --tag "v$ver" --in "$W/in" --out "$W/out" --dry > /dev/null 2>&1) || fail "dry run on a good set failed"
cases=$((cases + 1))
[ "$before" = "$(snap)" ] || fail "a dry run changed something outside its output folder"
[ -s "$W/out/SHA256SUMS" ] || fail "a dry run wrote no SHA256SUMS into its output folder"

if [ -n "$bad" ]; then echo "release-collect: FAILED${bad}" | cut -c1-600; exit 1; fi
echo "release-collect: OK $cases cases (version $ver; accepts a good set, refuses a wrong tag, other versions, empty sets, bad names, blank notes; SHA256SUMS verifies; a dry run writes only its output folder)"
