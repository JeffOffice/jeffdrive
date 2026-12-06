#!/bin/sh
# Decides and checks what a JeffDrive release publishes. The release workflow (.github/workflows/release.yml) calls it; it runs the same
# way here on a folder of files (tools/check_release_collect.sh proves it with fake files). It never talks to GitHub and creates nothing
# outside its --out folder.
#
# Collect:  collect.sh --tag vX.Y.Z --in DIR --out DIR [--dry] [--prerelease true|false] [--title T] [--notes-file F] [--notes-source S]
#   - the tag must be "v" + packaging/version.sh's output (version.sh of the checkout this script is in), or nothing else is looked at;
#   - DIR (the downloaded artifacts: files, or one level of folders holding files) must hold exactly the files named in the list below,
#     each carrying that version in its name, none empty, none a link; anything else is refused, never skipped;
#   - the files are copied flat into --out (which must not exist or be empty) and SHA256SUMS is written there and checked with
#     sha256sum -c; then the list that is (dry) or will be (not dry) published is printed: name, size, sha256, then the title and notes source;
#   - without --dry a title and a non-blank notes file are required too (a dry run only reports what is missing).
# Verify:   collect.sh --verify DIR --tag vX.Y.Z      (the publishing job re-checks the folder it got: names, SHA256SUMS, nothing extra)
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
refuse() { echo "collect: REFUSED; $*" >&2; exit 1; }

tag="" in="" out="" dry=0 pre="true" title="" notes="" notessrc="" verify=""
while [ $# -gt 0 ]; do
  case $1 in
    --tag) tag=${2-}; shift 2 ;;
    --in) in=${2-}; shift 2 ;;
    --out) out=${2-}; shift 2 ;;
    --dry) dry=1; shift ;;
    --prerelease) pre=${2-}; shift 2 ;;
    --title) title=${2-}; shift 2 ;;
    --notes-file) notes=${2-}; shift 2 ;;
    --notes-source) notessrc=${2-}; shift 2 ;;
    --verify) verify=${2-}; shift 2 ;;
    *) refuse "unknown argument $1" ;;
  esac
done

# 1. The tag is the version.
ver=$("$root/packaging/version.sh") || refuse "packaging/version.sh failed"
printf '%s\n' "$ver" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+$' || refuse "version.sh printed '$ver', not X.Y.Z"
[ -n "$tag" ] || refuse "no --tag"
printf '%s\n' "$tag" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+$' || refuse "tag '$tag' is not of the form vX.Y.Z"
[ "$tag" = "v$ver" ] || refuse "tag $tag does not match the version $ver at this commit (packaging/version.sh); the tag must be v$ver"

# 2. The names. Checks every file under $1 (to depth $2 folders) and prints "<kind> <path>" lines on stdout; refuses on the first problem.
check_names() {
  d=$1; depth=$2
  [ -d "$d" ] || refuse "$d is not a folder"
  (cd "$d" && find . -mindepth 1 -name '*[!A-Za-z0-9._-]*' | grep -q .) && refuse "a file or folder name in $d has a character other than letters, digits, . _ -"
  (cd "$d" && find . -mindepth 1 ! -type f ! -type d | grep -q .) && refuse "$d holds a link or a special file"
  (cd "$d" && find . -mindepth $((depth + 2)) | grep -q .) && refuse "$d is nested deeper than the downloaded artifacts can be"
  list=$(cd "$d" && find . -mindepth 1 -maxdepth $((depth + 1)) -type f | sed 's|^\./||' | LC_ALL=C sort)
  [ -n "$list" ] || refuse "no files in $d"
  seen=""; ndeb=0; nimg=0; nwin=0
  for f in $list; do
    b=${f##*/}
    [ "$b" = SHA256SUMS ] && [ "$depth" = 0 ] && continue   # (the publishing job's folder holds it; a collected set must not)
    [ -s "$d/$f" ] || refuse "$f is empty"
    case " $seen " in *" $b "*) refuse "$b appears twice" ;; esac
    seen="$seen $b"
    case $b in
      jeffdrive_"$ver"_[a-z0-9]*.deb) ndeb=$((ndeb + 1)) ;;
      JeffDrive-"$ver"-x86_64.AppImage) nimg=$((nimg + 1)) ;;
      # (the Windows installer: the updater takes the asset whose name ends in Setup.exe; build.yml's windows-installer job makes it)
      JeffDrive-"$ver"-Setup.exe) nwin=$((nwin + 1)) ;;
      # (the macOS disk image: build.yml's macos-dmg job makes it. It is allowed, but not required yet: the beta may go out without it, and
      # the release workflow does not download that artifact yet)
      JeffDrive-"$ver".dmg) ;;
      jeffdrive_*.deb|JeffDrive-*.AppImage|JeffDrive-*-Setup.exe|JeffDrive-*.dmg) refuse "$b carries another version than $ver (the tag's)" ;;
      *) refuse "$b is not a file a release may carry (expected jeffdrive_${ver}_<arch>.deb, JeffDrive-${ver}-x86_64.AppImage, JeffDrive-${ver}-Setup.exe, and optionally JeffDrive-${ver}.dmg)" ;;
    esac
  done
  [ $ndeb -ge 1 ] || refuse "no jeffdrive_${ver}_<arch>.deb in $d"
  [ $nimg -ge 1 ] || refuse "no JeffDrive-${ver}-x86_64.AppImage in $d"
  [ $nwin -ge 1 ] || refuse "no Windows installer JeffDrive-${ver}-Setup.exe in $d"
  if [ "$depth" = 0 ]; then printf '%s\n' "$list" | grep -vx SHA256SUMS; else printf '%s\n' "$list"; fi
}

if [ -n "$verify" ]; then
  files=$(check_names "$verify" 0) || exit 1
  [ -f "$verify/SHA256SUMS" ] || refuse "no SHA256SUMS in $verify"
  (cd "$verify" && sha256sum -c --quiet SHA256SUMS >/dev/null 2>&1) || refuse "SHA256SUMS does not verify in $verify"
  for f in $files; do grep -q "  $f\$" "$verify/SHA256SUMS" || refuse "$f is not listed in SHA256SUMS"; done
  [ "$(grep -c . "$verify/SHA256SUMS")" = "$(printf '%s\n' "$files" | grep -c .)" ] || refuse "SHA256SUMS lists a file that is not there or lists one twice"
  echo "collect: verified $(printf '%s\n' "$files" | grep -c .) files against SHA256SUMS ($tag)"
  exit 0
fi

[ -n "$in" ] && [ -n "$out" ] || refuse "usage: collect.sh --tag vX.Y.Z --in DIR --out DIR [--dry] ..."
files=$(check_names "$in" 1) || exit 1
case $pre in true|false) ;; *) refuse "--prerelease must be true or false" ;; esac
if [ $dry -eq 0 ]; then
  [ -n "$(printf '%s' "$title" | tr -d ' \t')" ] || refuse "no release title (the workflow input title)"
  [ -f "$notes" ] && [ -n "$(tr -d ' \t\r\n' < "$notes" | head -c 1)" ] || refuse "no release notes (the workflow input notes is blank)"
fi

# 3. Copy flat, write SHA256SUMS, check it.
[ -e "$out" ] && { [ -d "$out" ] && [ -z "$(ls -A "$out")" ] || refuse "$out exists and is not an empty folder"; }
mkdir -p "$out" || refuse "cannot make $out"
for f in $files; do cp -- "$in/$f" "$out/${f##*/}" || refuse "cannot copy $f"; done
(cd "$out" && sha256sum -- $(LC_ALL=C ls) > SHA256SUMS && sha256sum -c --quiet SHA256SUMS >/dev/null) || refuse "SHA256SUMS did not verify"

# 4. The list.
if [ $dry -eq 1 ]; then echo "collect: DRY RUN. This is what WOULD be published as release $tag; no tag and no release is created."
else echo "collect: files to publish as release $tag"; fi
for f in $(cd "$out" && LC_ALL=C ls); do
  printf '  %10d bytes  %s  %s\n' "$(wc -c < "$out/$f")" "$(sha256sum < "$out/$f" | cut -d' ' -f1)" "$f"
done
echo "  prerelease: $pre"
if [ -n "$title" ]; then echo "  release title: $title"; else echo "  release title: (none given)"; fi
if [ -f "$notes" ] && [ -n "$(tr -d ' \t\r\n' < "$notes" | head -c 1)" ]; then echo "  release notes: $(wc -c < "$notes") bytes from ${notessrc:-$notes}"; else echo "  release notes: (none given; from ${notessrc:-no source})"; fi
n=$(printf '%s\n' "$files" | grep -c .)
echo "collect: OK $n files + SHA256SUMS for $tag (version $ver)$( [ $dry -eq 1 ] && echo ', dry: nothing published')"
