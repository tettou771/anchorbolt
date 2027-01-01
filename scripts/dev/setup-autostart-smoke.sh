#!/usr/bin/env bash
# setup-autostart smoke test (Linux): the state and the questions of
# `anchorbolt setup-autostart`, driven on a pseudo terminal (lib/pty-answers.py).
#
#   1. status and a run without a terminal: state only, nothing written.
#   2. Registering: Enter asks again at the questions without a default, the
#      default method follows the desktop session, the last [y/n] decides.
#   3. An entry changed by hand, one written by an older version, both entries at
#      once, a file of the same name that is not ours, a failing systemctl.
#   4. Removing; an app found only through "app" in the config of its folder.
#   5. The old name `autostart` only names the new one; deploy --autostart registers
#      without questions.
#
# Nothing of this user is touched: HOME and XDG_* are in a temp dir, and systemctl
# is a script that records its calls. Nothing listens and no app runs.
#
#   scripts/dev/setup-autostart-smoke.sh <path to anchorbolt binary>
#
# Needs python3 and git. Takes a few seconds. KEEP=1 keeps the temp dir.
set -u

BIN=${1:-}
if [ "$#" -ne 1 ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary>" >&2
    exit 2
fi
if [ "$(uname -s)" != Linux ]; then
    echo 'SKIP: setup-autostart is Linux only for now'
    exit 0
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
SDIR=$(cd "$(dirname "$0")" && pwd)
for t in python3 git; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-autostart.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
trap 'if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "${T:?}"; fi' EXIT
export XDG_STATE_HOME=$T/state XDG_CONFIG_HOME=$T/config HOME=$T/home
export ANCHORBOLT_TEST_RD_ROOT=$T/no-rdesk
unset SSH_CONNECTION DISPLAY WAYLAND_DISPLAY
mkdir -p "$T/tools" "$T/fake" "$HOME" "$ANCHORBOLT_TEST_RD_ROOT"

FAILS=0
CHECKS=0
check() {  # $1 = text, rest = command; PASS when it succeeds
    local what=$1; shift
    CHECKS=$((CHECKS + 1))
    if "$@"; then echo "PASS $what"; else echo "FAIL $what"; FAILS=$((FAILS + 1)); fi
}
has() { grep -Fq -- "$1" "$T/out"; }
hasnt() { ! has "$1"; }
missing() { [ ! -e "$1" ]; }
same_file() { cmp -s "$1" "$2"; }

# systemctl: one word per file in $T/fake, calls in $T/calls. Without $T/fake/up
# it does not answer, as on a machine without a systemd user session.
cat > "$T/tools/systemctl" <<FAKE
#!/bin/sh
d=$T/fake
echo "\$*" >> "$T/calls"
if [ "\$1" = --version ]; then echo "systemd 255 (fake)"; exit 0; fi
[ -e "\$d/up" ] || { echo "no user session" >&2; exit 1; }
case "\$2 \$3" in
    "is-active graphical-session.target")
        if [ -e "\$d/target" ]; then echo active; else echo inactive; exit 3; fi ;;
    is-active*) if [ -e "\$d/running" ]; then echo active; else echo inactive; exit 3; fi ;;
    is-enabled*) if [ -e "\$d/enabled" ]; then echo enabled; else echo disabled; exit 1; fi ;;
    enable*)
        if [ -e "\$d/enable-fails" ]; then echo "fake enable error" >&2; exit 1; fi
        touch "\$d/enabled" ;;
    disable*) rm -f "\$d/enabled" ;;
    start*|restart*|stop*) echo "\$*" >> "$T/started" ;;
esac
exit 0
FAKE
chmod +x "$T/tools/systemctl"
export PATH=$T/tools:$PATH

session() {  # words: up target running enabled enable-fails
    rm -f "$T"/fake/*
    local w; for w in "$@"; do touch "$T/fake/$w"; done
}
forget() { rm -rf "${XDG_CONFIG_HOME:?}"; rm -f "$T/calls"; }
ask() {  # PROMPT ANSWER ... [-- ARG...]: default app, or the arguments after --
    local pairs=() args=(-p "$APP")
    while [ $# -gt 0 ]; do
        if [ "$1" = -- ]; then shift; args=("$@"); break; fi
        pairs+=("$1"); shift
    done
    python3 -I "$SDIR/lib/pty-answers.py" ${pairs[@]+"${pairs[@]}"} -- \
        "$BIN" setup-autostart "${args[@]}" > "$T/out" 2>&1
}
quiet() { "$BIN" "$@" < /dev/null > "$T/out" 2>&1; }
asks() { local want=$1; shift; ask "$@"; RC=$?; [ "$RC" = "$want" ] || { cat "$T/out"; echo "exit $RC, not $want"; return 1; }; }
runs() { local want=$1; shift; quiet "$@"; RC=$?; [ "$RC" = "$want" ] || { cat "$T/out"; echo "exit $RC, not $want"; return 1; }; }

MENU='quit [q] :'
APP=$T/apps/myApp
mkdir -p "$APP/bin"
printf '#!/bin/sh\ntouch "%s"\n' "$T/app-ran" > "$APP/bin/myApp"
chmod +x "$APP/bin/myApp"
printf '{"denyCall":true}\n' > "$APP/anchorbolt.json"
# The entry names: folder name and FNV-1a of the path (as released versions write them).
NAME=$(python3 -I -c '
import sys
h = 1469598103934665603
for b in sys.argv[1].encode(): h = (h ^ b) * 1099511628211 % 2**64
print("anchorbolt-myApp-%08x" % (h % 2**32))' "$APP")
UNIT=$XDG_CONFIG_HOME/systemd/user/$NAME.service
DESK=$XDG_CONFIG_HOME/autostart/$NAME.desktop
EXEC="\"$BIN\" start -p \"$APP\""

echo '--- 1. state only'
session up target
check '1. status without an entry: exit 0' runs 0 setup-autostart status -p "$APP"
check '1. it says no' has 'registered   no  (only entries written by this command are looked at)'
check '1. it names both files' eval 'has "$UNIT" && has "$DESK"'
check '1. no terminal: exit 1' runs 1 setup-autostart -p "$APP"
check '1. no terminal: the command to run' has "anchorbolt setup-autostart -p '$APP'"
check '1. nothing was written' missing "$XDG_CONFIG_HOME"

echo '--- 2. registering'
check '2. no default at the menu and the last question' asks 0 "$MENU" '' "$MENU" r 'Method [1] :' '' '[y/n]' '' '[y/n]' n
check '2. n writes nothing' eval 'has "Nothing changed." && missing "$UNIT" && missing "$DESK"'
check '2. target active: the unit is the default, with the reason' has \
    'Enter takes 1: graphical-session.target is active'
check '2. quit' asks 0 "$MENU" q
check '2. end of input' asks 0 "$MENU" ^D
check '2. still nothing written' missing "$XDG_CONFIG_HOME"
check '2. Enter takes the unit' asks 0 "$MENU" r 'Method [1] :' '' '[y/n]' y
check '2. the file is named before the question' has "writes    $UNIT  (new file)"
check '2. its whole content is shown' eval '! grep . "$UNIT" | sed "s/^/              /" | grep -Fvx -f "$T/out" | grep -q .'
check '2. the unit runs start -p' grep -Fxq "ExecStart=$EXEC" "$UNIT"
check '2. it is enabled' grep -Fxq -- "--user enable $NAME.service" "$T/calls"
check '2. nothing is started' eval 'missing "$T/started" && missing "$T/app-ran"'
session up target enabled running
check '2. status: exit 0' runs 0 setup-autostart status -p "$APP"
check '2. status: unit' has 'registered   yes, systemd user unit'
check '2. status: command' has "command      $EXEC"
check '2. status: config' has "config       $APP/anchorbolt.json  (found)"
check '2. status: refusals of the config' has 'refusal settings in it now: denyCall'
check '2. status: state' has 'state        enabled, running now'
check '2. status: how to stop it' has "systemctl --user stop $NAME.service"
check '2. status: no difference' hasnt 'differs'
cp "$UNIT" "$T/unit"
check '2. again: nothing to change' asks 0 "$MENU" r 'Method [1] :' ''
check '2. again: says so' eval 'has "Already registered; nothing to change." && same_file "$UNIT" "$T/unit"'
session up target
check '2. a unit that is not enabled is enabled' asks 0 "$MENU" r 'Method [1] :' '' 'Enable it? [y/n]' y
check '2. enabled now, same file' eval '[ -e "$T/fake/enabled" ] && same_file "$UNIT" "$T/unit"'
session up enabled running
export DISPLAY=:99
check '2. target not active: status says so' runs 0 setup-autostart status -p "$APP"
check '2. target not active: the line' has 'graphical-session.target, which is not active now'
check '2. to the desktop entry' asks 0 "$MENU" r 'Method [1] :' 2 '[y/n]' y
check '2. the removed file is named' has "removes   $UNIT"
check '2. the running start is named' has "systemctl --user stop $NAME.service"
check '2. one entry per app' eval '[ -f "$DESK" ] && missing "$UNIT" && missing "$T/fake/enabled"'
check '2. the entry runs start -p' grep -Fxq "Exec=$EXEC" "$DESK"
forget
check '2. desktop without the target: the desktop entry is the default' asks 0 "$MENU" r 'Method [1] :' '' '[y/n]' y
check '2. with the reason' has 'Enter takes 1: this desktop has not reached graphical-session.target'
check '2. desktop entry written' eval '[ -f "$DESK" ] && missing "$UNIT"'
forget
export SSH_CONNECTION='192.0.2.1 1 192.0.2.2 22'
check '2. no desktop session: Enter asks again' asks 0 "$MENU" r 'Method [1/2] :' '' 'Method [1/2] :' 1 '[y/n]' y
check '2. with the reason' has 'No default: no desktop session is seen from this terminal'
check '2. the chosen one is written' eval '[ -f "$UNIT" ] && missing "$DESK"'
unset SSH_CONNECTION DISPLAY
forget
session
check '2. no systemd user session: not asked' asks 0 "$MENU" r '[y/n]' y
check '2. the reason' has 'systemd user unit: not possible here (systemctl --user does not answer)'
check '2. desktop entry' test -f "$DESK"

echo '--- 3. other entries'
cp "$DESK" "$T/desk"
sed "1s/.*/# Written by 'anchorbolt autostart on'; 'anchorbolt autostart off' removes it./" "$T/desk" > "$DESK"
cp "$DESK" "$T/old-desk"
check '3. older version: status' runs 0 setup-autostart status -p "$APP"
check '3. older version: not a difference' eval 'has "yes, desktop autostart entry" && hasnt "by hand" && hasnt "differs"'
check '3. older version: nothing to change' asks 0 "$MENU" r
check '3. older version: kept' eval 'has "Already registered; nothing to change." && same_file "$DESK" "$T/old-desk"'
sed "s/^Exec=.*/& --no-screenshots --deny-call --port 4000/" "$T/desk" > "$DESK"
cp "$DESK" "$T/edited"
check '3. changed by hand: n' asks 0 "$MENU" s "$MENU" r '[y/n]' n
check '3. changed by hand: the state' has 'yes, desktop autostart entry, changed by hand (the command line differs)'
check '3. changed by hand: now' has "now  $EXEC --no-screenshots --deny-call --port 4000"
check '3. changed by hand: new' has "new  $EXEC"
check '3. changed by hand: an option with its key' has \
    "drops     --no-screenshots  (to keep it, write \"noScreenshots\": true in"
check '3. changed by hand: an option the config has is not lost' hasnt 'drops     --deny-call'
check '3. changed by hand: another option' has 'drops     --port 4000'
check '3. changed by hand: what y loses' has 'The changes made by hand are lost. [y/n]'
check '3. changed by hand: kept after n' same_file "$DESK" "$T/edited"
check '3. changed by hand: y' asks 0 "$MENU" r '[y/n]' y
check '3. changed by hand: replaced' same_file "$DESK" "$T/desk"
mkdir -p "$(dirname "$UNIT")"
cp "$T/unit" "$UNIT"
session up target enabled
check '3. both entries: no default' asks 0 "$MENU" r 'Method [1/2] :' '' 'Method [1/2] :' 1 '[y/n]' y
check '3. both entries: one is left' eval '[ -f "$UNIT" ] && missing "$DESK"'
mkdir -p "$UNIT.d"; printf '[Service]\n' > "$UNIT.d/more.conf"
check '3. drop-in: shown' asks 0 "$MENU" s "$MENU" q
check '3. drop-in: named' eval 'has "changed by hand (it has drop-in files)" && has "$UNIT.d/more.conf"'
rm -r "${UNIT:?}.d"
session up target enabled enable-fails
sed 's/^RestartSec=.*/RestartSec=1/' "$T/unit" > "$UNIT"
cp "$UNIT" "$T/before"
check '3. enable fails: exit 1' asks 1 "$MENU" r 'Method [1] :' '' '[y/n]' y
check '3. enable fails: the error' has 'fake enable error'
check '3. enable fails: the file from before is back' same_file "$UNIT" "$T/before"
forget
check '3. enable fails: new file' asks 1 "$MENU" r 'Method [1] :' '' '[y/n]' y
check '3. enable fails: no file is left' missing "$UNIT"
forget
session up target
mkdir -p "$(dirname "$UNIT")"
printf '[Service]\nExecStart=/bin/true\n' > "$UNIT"
cp "$UNIT" "$T/foreign"
check '3. not ours: status' runs 0 setup-autostart status -p "$APP"
check '3. not ours: said' eval 'has "registered   no" && has "not ours     $UNIT"'
check '3. not ours: the other method' asks 0 "$MENU" r '[y/n]' y
check '3. not ours: left alone' eval 'same_file "$UNIT" "$T/foreign" && [ -f "$DESK" ]'
check '3. not ours: only ours is removed' asks 0 "$MENU" d '[y/n]' y
check '3. not ours: still there' eval 'same_file "$UNIT" "$T/foreign" && missing "$DESK"'

echo '--- 4. removing, and an app from the config'
forget
session up target
check '4. register' asks 0 "$MENU" r 'Method [1] :' '' '[y/n]' y
check '4. remove, n' asks 0 "$MENU" d '[y/n]' '' '[y/n]' n
check '4. still there' eval 'has "deletes   $UNIT" && [ -f "$UNIT" ]'
touch "$T/fake/running"
mv "$APP/bin/myApp" "$T/myApp.away"
check '4. no app there: removing is still offered' asks 0 'remove [d] / show the file [s] / quit [q] :' d '[y/n]' y
check '4. the running start is named' has "systemctl --user stop $NAME.service"
check '4. removed and disabled' eval 'missing "$UNIT" && missing "$T/fake/enabled" && missing "$T/started"'
check '4. no app and no entry: exit 1' asks 1
check '4. it lists where it looked' has "$APP/bin/myApp"
mv "$T/myApp.away" "$APP/bin/player"
printf '{"app":"bin/player"}\n' > "$APP/anchorbolt.json"
check '4. app named by the config' asks 0 "$MENU" r 'Method [1] :' '' '[y/n]' y
check '4. the entry names the folder' grep -Fxq "ExecStart=$EXEC" "$UNIT"
forget

echo '--- 5. the old name, and deploy'
for a in '' on off status --help 'on --desktop-file'; do
    # shellcheck disable=SC2086
    check "5. autostart $a: exit 1" runs 1 autostart $a
    check "5. autostart $a: the new name" has "'autostart' is now 'setup-autostart'. Nothing was done."
done
for a in on off --desktop-file; do
    check "5. setup-autostart $a: exit 1" runs 1 setup-autostart "$a" -p "$APP"
done
check '5. nothing written' missing "$XDG_CONFIG_HOME"
cat > "$T/tools/trusscli" <<'FAKE'
#!/bin/sh
[ "$*" = "build --help" ] && echo "  --yes"
if [ "$1" = build ] && [ "$5" != "" ]; then
    mkdir -p "$5/bin"
    printf '#!/bin/sh\n' > "$5/bin/$(basename "$5")"
    chmod +x "$5/bin/$(basename "$5")"
fi
exit 0
FAKE
chmod +x "$T/tools/trusscli"
git init -q "$T/src/show"
echo v0.9.1 > "$T/src/show/.trussc-version"
git -C "$T/src/show" add .trussc-version
git -C "$T/src/show" -c user.name=smoke -c user.email=smoke@example.invalid commit -q -m app
check '5. deploy without a flag or a terminal' runs 0 deploy --no-kiosk "file://$T/src/show" "$T/apps/show"
check '5. it names the command' eval 'has "anchorbolt setup-autostart -p" && missing "$XDG_CONFIG_HOME"'
check '5. deploy --autostart asks nothing' runs 0 deploy --no-kiosk --autostart "file://$T/src/show" "$T/apps/show"
check '5. registered' eval 'has "Written and enabled." && ls "$XDG_CONFIG_HOME"/systemd/user/anchorbolt-show-*.service > /dev/null'
check '5. it names the command to change it' has "anchorbolt setup-autostart -p '$T/apps/show'"
check '5. deploy again: already registered' runs 0 deploy --no-kiosk --autostart "file://$T/src/show" "$T/apps/show"
check '5. it names status' has "anchorbolt setup-autostart status -p '$T/apps/show'"
check '5. nothing was started in the whole run' eval 'missing "$T/started" && missing "$T/app-ran"'

echo "$CHECKS checks, $FAILS failed"
[ "$FAILS" -eq 0 ]
