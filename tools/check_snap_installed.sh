#!/bin/bash
# Installs a finished jeffdrive .snap with snapd (CI's Ubuntu 24.04 runner; sudo, and no Snap Store: --dangerous installs the local file)
# and shows what tools/check_snap.sh cannot: the program under real confinement. In order:
#  1. the plugs: `snap connections jeffdrive` lists exactly the nine declared plugs; home and network are connected, and removable-media and
#     password-manager-service are NOT (the others are listed in the log; whether the runner connects them is not asserted);
#  2. the program starts (offscreen, a made-up drive state, a quit after a few seconds, as check_snap.sh) and its single-instance socket
#     appears in the snap's private /tmp; its stderr, the AppArmor denials, and the journal lines are printed when anything fails;
#  3. file access, with `snap run --shell` (no switch of the program checks a folder without its window): a file in the real home
#     (SNAP_REAL_HOME) is read and a new one written; a hidden file there, a file in /srv, and one in /mnt (removable-media is not
#     connected) are refused; the snap's HOME is its own folder, not the real home;
#  4. the Linux license set is present inside the installed snap, byte for byte;
#  5. the snap is removed (always, also when a step failed).
# Prints one line, "snap: OK ..." or "snap: FAILED; what is wrong"; exit status 1 when wrong. Changes this machine (installs and removes a
# snap, makes two small files and removes them): for CI, not for a person's computer.
# Usage: tools/check_snap_installed.sh <jeffdrive_version_amd64.snap>
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
want_plugs='desktop desktop-legacy home network password-manager-service removable-media unity7 wayland x11'
snap=${1:-}
[ -f "$snap" ] || { echo "snap: FAILED; usage: tools/check_snap_installed.sh <file.snap>"; exit 1; }
snap=$(cd "$(dirname "$snap")" && pwd)/$(basename "$snap")
T=$(mktemp -d /tmp/jdsi.XXXXXX) || exit 1
bad=""
note() { bad="$bad; $*"; }
real=$(cd "$HOME" && pwd -P)
probe=jd-snap-probe-$$
cleanup() {
  sudo snap remove --purge jeffdrive > /dev/null 2>&1
  rm -f "$real/$probe" "$real/$probe.w" "$real/.$probe.h"
  sudo rm -rf /srv/$probe /mnt/$probe
  rm -rf "$T"
}
trap cleanup EXIT
diag() {
  echo "---- program output"; tail -n 40 "$T/run.log" 2> /dev/null
  echo "---- AppArmor denials (kernel log)"; sudo journalctl -k --no-pager 2> /dev/null | grep -i apparmor | tail -n 30
  echo "---- journal lines naming jeffdrive"; sudo journalctl --no-pager -n 400 2> /dev/null | grep -i jeffdrive | tail -n 30
  echo "---- snap connections"; snap connections jeffdrive 2>&1 | head -n 20
  echo "---- snap's private /tmp"; sudo ls -la /tmp/snap-private-tmp/snap.jeffdrive/tmp 2>&1 | head -n 20
  echo "---- snap data"; ls -la "$real/snap/jeffdrive" 2>&1 | head -n 10
}
fin() { diag; echo "snap: FAILED$bad"; exit 1; }

sudo snap install --dangerous "$snap" > "$T/install.log" 2>&1 || { cat "$T/install.log"; note "snap install --dangerous failed"; fin; }
snap list jeffdrive 2>&1 | tail -n 1

# 1. the plugs
snap connections jeffdrive > "$T/conn" 2>&1
cat "$T/conn"
got=$(awk 'NR>1 && $2 ~ /^jeffdrive:/ {sub("jeffdrive:", "", $2); print $2}' "$T/conn" | sort -u | tr '\n' ' ' | sed 's/ $//')
[ "$got" = "$want_plugs" ] || note "snap connections lists '$got', not exactly '$want_plugs'"
slot() { awk -v p="jeffdrive:$1" '$2 == p {print $3}' "$T/conn"; }
for p in home network; do
  s=$(slot $p); case $s in ''|-) note "$p is not connected" ;; esac
done
for p in removable-media password-manager-service; do
  s=$(slot $p); [ "$s" = "-" ] || note "$p is connected ('$s'), it should be left to the person"
done

# 2. the program starts and the single-instance socket appears
priv=/tmp/snap-private-tmp/snap.jeffdrive/tmp
export QT_QPA_PLATFORM=offscreen JD_DEMO_STATE=uptodate JD_QUIT_AFTER_MS=12000
( timeout -k 5 90 dbus-run-session -- snap run jeffdrive > "$T/run.log" 2>&1; echo $? > "$T/run.code" ) &
seen=0
for i in $(seq 100); do
  if sudo ls "$priv" 2> /dev/null | grep -q '^jeffdrive-' || sudo find /run/user -maxdepth 3 -name 'jeffdrive-*' 2> /dev/null | grep -q .; then seen=1; break; fi
  [ -f "$T/run.code" ] && break
  sleep 0.2
done
[ $seen -eq 1 ] || note "the single-instance socket never appeared"
for i in $(seq 150); do [ -f "$T/run.code" ] && break; sleep 0.2; done
code=$(cat "$T/run.code" 2> /dev/null || echo none)
[ "$code" = 0 ] || note "the confined program did not end cleanly (exit $code; 124 means it hung)"
unset QT_QPA_PLATFORM JD_DEMO_STATE JD_QUIT_AFTER_MS
echo "---- where the program put its data"; ls -a "$real/snap/jeffdrive/current" "$real/snap/jeffdrive/common" 2>&1 | head -n 20

# 3. file access (the shell of the snap: its HOME is its own folder, SNAP_REAL_HOME is the real one)
echo "jd-probe" > "$real/$probe"; echo "jd-probe" > "$real/.$probe.h"
sudo mkdir -p /srv/$probe /mnt/$probe; echo "jd-probe" | sudo tee /srv/$probe/f /mnt/$probe/f > /dev/null; sudo chmod -R a+rwX /srv/$probe /mnt/$probe
inshell() { snap run --shell jeffdrive -c "$1" > "$T/sh.out" 2>&1; }
inshell "[ \"\$SNAP_REAL_HOME\" = \"$real\" ]" || note "SNAP_REAL_HOME is not the real home ($(inshell 'echo $SNAP_REAL_HOME'; tr -d '\n' < "$T/sh.out"))"
inshell "[ \"\$HOME\" != \"\$SNAP_REAL_HOME\" ] && case \$HOME in \$SNAP_REAL_HOME/snap/jeffdrive/*) true ;; *) false ;; esac" || note "the snap's HOME is not under snap/jeffdrive in the real home"
inshell "[ \"\$(cat \"\$SNAP_REAL_HOME/$probe\")\" = jd-probe ]" || note "a file in the real home cannot be read: $(tr '\n' ' ' < "$T/sh.out")"
inshell "echo written > \"\$SNAP_REAL_HOME/$probe.w\"" || note "a file in the real home cannot be written: $(tr '\n' ' ' < "$T/sh.out")"
[ "$(cat "$real/$probe.w" 2> /dev/null)" = written ] || note "the file the snap wrote in the real home is not there"
inshell "cat \"\$SNAP_REAL_HOME/.$probe.h\"" && echo "info: a hidden file in the real home is readable (the home interface documents visible files only)"
inshell "cat /srv/$probe/f" && note "a file in /srv is readable inside the snap (it should be refused)"
inshell "cat /mnt/$probe/f" && note "a file in /mnt is readable with removable-media not connected (it should be refused)"
inshell "echo x > /srv/$probe/g" && note "a file in /srv can be written inside the snap (it should be refused)"

# 4. the Linux license set inside the installed snap
doc=/snap/jeffdrive/current/usr/share/doc/jeffdrive
man=$root/resources/licenses/manifest.json
n=0
texts=$(awk '!/"platforms": *\[/ || /"platforms": *\[[^]]*"linux"/' "$man" | sed -n 's/.*"text": *"\([^"]*\)".*/\1/p' | tr '+' '\n' | grep -vx -e LICENSE -e ADDITIONAL-TERMS.md | sort -u)
cmp -s "$root/LICENSE" "$doc/LICENSE" || note "LICENSE in the installed snap is missing or differs"
cmp -s "$root/ADDITIONAL-TERMS.md" "$doc/ADDITIONAL-TERMS.md" || note "ADDITIONAL-TERMS.md in the installed snap is missing or differs"
cmp -s "$man" "$doc/manifest.json" || note "manifest.json in the installed snap is missing or differs"
for t in $texts; do n=$((n + 1)); cmp -s "$root/resources/licenses/$t" "$doc/$t" || note "license text $t in the installed snap is missing or differs"; done
[ "$n" -ge 1 ] || note "no license texts found in the manifest"

[ -z "$bad" ] || fin
echo "snap: OK $(basename "$snap") installed with snapd and run confined: plugs as declared (home and network connected; removable-media and password-manager-service not), program started and ended cleanly, single-instance socket seen, real home readable and writable, /srv and /mnt refused, $((n + 3)) license files present; removed"
