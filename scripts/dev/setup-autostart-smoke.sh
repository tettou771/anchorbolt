#!/usr/bin/env bash
# setup-autostart smoke test (Linux): the state and the questions of
# `anchorbolt setup-autostart`, driven on a pseudo terminal (lib/pty-answers.py).
#
#   1. status and a run without a terminal: state only, nothing written.
#   2. Registering: no question has a default, the recommended method follows the
#      desktop session, the last [y/n] decides.
#   3. An entry changed by hand (a token in it is not shown), links and drop-ins,
#      an entry written by an older version, both entries at once, a file of the same
#      name that is not ours, a failing systemctl.
#   4. Removing; an app found only through "app" in the config of its folder.
#   5. systemd-analyze verifies units for app paths with special characters.
#   6. The old name `autostart` only names the new one; deploy --autostart registers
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
RUN=
trap '[ -z "$RUN" ] || rm -rf "${RUN:?}"; if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "${T:?}"; fi' EXIT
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
        touch "\$d/enabled"
        if [ -e "\$d/enable-fails-late" ]; then echo "fake enable error" >&2; exit 1; fi ;;
    disable*) rm -f "\$d/enabled" ;;
    start*|restart*|stop*) echo "\$*" >> "$T/started" ;;
esac
exit 0
FAKE
chmod +x "$T/tools/systemctl"
export PATH=$T/tools:$PATH

session() {  # words: up target running enabled enable-fails enable-fails-late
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
check '2. no default at any question' asks 0 "$MENU" '' "$MENU" r 'Method [1/2] :' '' 'Method [1/2] :' 1 '[y/n]' '' '[y/n]' n
check '2. n writes nothing' eval 'has "Nothing changed." && missing "$UNIT" && missing "$DESK"'
check '2. target active: the unit is recommended, with the reason' eval \
    'has "Recommended: 1 (systemd user unit)" && has "graphical-session.target is active, so"'
check '2. quit' asks 0 "$MENU" q
check '2. end of input' asks 0 "$MENU" ^D
check '2. still nothing written' missing "$XDG_CONFIG_HOME"
check '2. register the unit' asks 0 "$MENU" r 'Method [1/2] :' 1 '[y/n]' y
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
check '2. again: nothing to change' asks 0 "$MENU" r 'Method [1/2] :' '' 'Method [1/2] :' 1
check '2. again: the one in use is recommended' eval 'has "Recommended: 1 (systemd user unit)" && has "it is used now."'
check '2. again: says so' eval 'has "Already registered; nothing to change." && same_file "$UNIT" "$T/unit"'
session up target
check '2. a unit that is not enabled is enabled' asks 0 "$MENU" r 'Method [1/2] :' 1 'Enable it? [y/n]' y
check '2. enabled now, same file' eval '[ -e "$T/fake/enabled" ] && same_file "$UNIT" "$T/unit"'
session up enabled running
export DISPLAY=:99
check '2. target not active: status says so' runs 0 setup-autostart status -p "$APP"
check '2. target not active: the line' has 'graphical-session.target, which is not active now'
check '2. to the desktop entry' asks 0 "$MENU" r 'Method [1/2] :' '' 'Method [1/2] :' 1 '[y/n]' y
check '2. a unit in use that would not start here is not recommended' eval \
    'has "Recommended: 1 (desktop autostart entry)" && has "the unit, used now, would not start on this desktop"'
check '2. the removed file is named' has "removes   $UNIT"
check '2. the running start is named' has "systemctl --user stop $NAME.service"
check '2. one entry per app' eval '[ -f "$DESK" ] && missing "$UNIT" && missing "$T/fake/enabled"'
check '2. the entry runs start -p' grep -Fxq "Exec=$EXEC" "$DESK"
forget
check '2. desktop without the target: the desktop entry' asks 0 "$MENU" r 'Method [1/2] :' '' 'Method [1/2] :' 1 '[y/n]' y
check '2. with the reason' eval 'has "Recommended: 1 (desktop autostart entry)" && has "this desktop has not reached graphical-session.target"'
check '2. desktop entry written' eval '[ -f "$DESK" ] && missing "$UNIT"'
forget
export SSH_CONNECTION='192.0.2.1 1 192.0.2.2 22'
check '2. no desktop session: Enter asks again' asks 0 "$MENU" r 'Method [1/2] :' '' 'Method [1/2] :' 1 '[y/n]' y
check '2. with the reason' eval 'has "No recommendation: no desktop session is seen from this terminal" && hasnt "Recommended"'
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
check '3. both entries: said, with a recommendation' eval 'has "the one not chosen is removed" && has "Recommended: 1 (systemd user unit)"'
check '3. both entries: one is left' eval '[ -f "$UNIT" ] && missing "$DESK"'
mkdir -p "$UNIT.d"; printf '[Service]\n' > "$UNIT.d/more.conf"
check '3. drop-in: shown' asks 0 "$MENU" s "$MENU" q
check '3. drop-in: named' eval 'has "changed by hand (it has drop-in files)" && has "$UNIT.d/more.conf"'
rm -r "${UNIT:?}.d"
session up target enabled enable-fails
sed 's/^RestartSec=.*/RestartSec=1/' "$T/unit" > "$UNIT"
cp "$UNIT" "$T/before"
check '3. enable fails: exit 1' asks 1 "$MENU" r 'Method [1/2] :' 1 '[y/n]' y
check '3. enable fails: the error' has 'fake enable error'
check '3. enable fails: the file from before is back' same_file "$UNIT" "$T/before"
check '3. enable fails: it says so' has 'is put back as it was.'
check '3. enable fails: it was enabled and stays so' test -e "$T/fake/enabled"
forget
check '3. enable fails: new file' asks 1 "$MENU" r 'Method [1/2] :' 1 '[y/n]' y
check '3. enable fails: no file is left' missing "$UNIT"
check '3. enable fails: it says so' has 'is removed again.'
session up target enable-fails-late
check '3. enable fails after making its link: new file' asks 1 "$MENU" r 'Method [1/2] :' 1 '[y/n]' y
check '3. neither file nor link is left' eval 'missing "$UNIT" && missing "$T/fake/enabled" && has "is removed again."'
mkdir -p "$(dirname "$UNIT")"
cp "$T/before" "$UNIT"
check '3. enable fails after making its link: replaced file' asks 1 "$MENU" r 'Method [1/2] :' 1 '[y/n]' y
check '3. put back, and not enabled' eval 'same_file "$UNIT" "$T/before" && missing "$T/fake/enabled" && has "is put back as it was."'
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

# In a desktop without the target, only the unit possible: still said that it would not start.
session up
mkdir -p "$(dirname "$DESK")"
rm "${UNIT:?}"
printf '[Desktop Entry]\nExec=/bin/true\n' > "$DESK"
export DISPLAY=:99
check '3. desktop file not ours, target not active' asks 0 "$MENU" r 'Write this file? [y/n]' n
check '3. only the unit is possible' has 'Only one is possible, so it is not asked.'
check '3. and it would not start here' has 'would not start on this desktop: graphical-session.target is not active'
unset DISPLAY
forget

session up target enabled
mkdir -p "$(dirname "$UNIT")"
sed 's/^Environment=.*/Environment="PATH=\/elsewhere\/bin"/' "$T/unit" > "$UNIT"
cp "$UNIT" "$T/path"
check '3. only PATH differs: status' runs 0 setup-autostart status -p "$APP"
check '3. only PATH differs: no difference said' eval 'hasnt differs && hasnt Environment && hasnt "by hand"'
check '3. only PATH differs: no terminal' runs 1 setup-autostart -p "$APP"
check '3. only PATH differs: not said there either' eval 'hasnt differs && hasnt Environment'
check '3. only PATH differs: registering again' asks 0 "$MENU" r 'Method [1/2] :' 1 'Replace the file? [y/n]' n
check '3. only PATH differs: shown before the question' eval \
    'hasnt differs && has "now  \"PATH=/elsewhere/bin\"" && grep -Fq "new  \"PATH=$T/tools:" "$T/out" && same_file "$UNIT" "$T/path"'
sed 's/^Restart=.*/Restart=always/' "$T/path" > "$UNIT"
check '3. PATH and another line: status' runs 0 setup-autostart status -p "$APP"
check '3. PATH and another line: only the other one' eval 'has differs && has "now  always" && hasnt Environment'
sed '/^Environment=/d' "$T/unit" > "$UNIT"
check '3. no PATH line at all: status' runs 0 setup-autostart status -p "$APP"
check '3. no PATH line at all: a difference' eval 'has differs && has "now  (not there)"'
forget
session up target enabled
SECRET=tc-0123456789abcdef
mkdir -p "$(dirname "$UNIT")"
sed "s/^ExecStart=.*/& --token $SECRET --pair $SECRET/; s/^Type=.*/&\nEnvironment=\"API_KEY=$SECRET x\" B=$SECRET\nExecStartPre=\/bin\/x \\\\\n  --token \\\\\n  $SECRET/" "$T/unit" > "$UNIT"
check '3. the fixture has the token' [ "$(grep -Fc "$SECRET" "$UNIT")" = 3 ]
check '3. token: status' runs 0 setup-autostart status -p "$APP"
check '3. token: not in status' eval 'hasnt "$SECRET" && has "$EXEC --token *** --pair ***"'
check '3. token: nor in the values of the environment' has 'now  "API_KEY=***" B=***'
check '3. token: no terminal' runs 1 setup-autostart -p "$APP"
check '3. token: not there either' hasnt "$SECRET"
check '3. token: registering again' asks 0 "$MENU" r 'Method [1/2] :' 1 '[y/n]' n
check '3. token: not in the plan' eval 'hasnt "$SECRET" && has "drops     --token *** --pair ***"'
check '3. token: show the file' asks 0 "$MENU" s "$MENU" q
check '3. token: shown as it is, and announced' eval 'has "$SECRET" && has "a token in it is not hidden here"'
forget

mkdir -p "$UNIT.d"; printf '[Service]\n' > "$UNIT.d/more.conf"
check '3. drop-ins left from before: n' asks 0 "$MENU" r 'Method [1/2] :' 1 '[y/n]' n
check '3. drop-ins left from before: in the plan' has "leaves    $UNIT.d  (its drop-in files still apply)"
forget

mkdir -p "$(dirname "$UNIT")"
cp "$T/before" "$T/elsewhere.service"
ln -s "$T/elsewhere.service" "$UNIT"
session up target enabled
check '3. link: status' runs 0 setup-autostart status -p "$APP"
check '3. link: said' has "a link to $T/elsewhere.service"
session up target enabled enable-fails
check '3. link: enable fails' asks 1 "$MENU" r 'Method [1/2] :' 1 '[y/n]' y
check '3. link: in the plan' has 'the link is replaced, that file stays'
check '3. link: put back as a link' [ "$(readlink "$UNIT")" = "$T/elsewhere.service" ]
session up target enabled
check '3. link: y' asks 0 "$MENU" r 'Method [1/2] :' 1 '[y/n]' y
check '3. link: replaced, its file stays' eval '[ ! -L "$UNIT" ] && same_file "$UNIT" "$T/unit" && same_file "$T/elsewhere.service" "$T/before"'
rm "${UNIT:?}"
ln -s "$T/gone" "$UNIT"
session up target
check '3. dead link: status' runs 0 setup-autostart status -p "$APP"
check '3. dead link: said' eval 'has "systemd user unit, but the file leads nowhere" && has "a link to $T/gone, which is not there" && hasnt "registered   no"'
check '3. dead link: n' asks 0 "$MENU" r 'Method [1/2] :' 1 '[y/n]' n
check '3. dead link: kept, and in the plan' eval '[ -L "$UNIT" ] && [ "$(grep -Fc "a link to $T/gone" "$T/out")" = 2 ]'
session up target enable-fails
check '3. dead link: enable fails' asks 1 "$MENU" r 'Method [1/2] :' 1 '[y/n]' y
check '3. dead link: put back' [ "$(readlink "$UNIT")" = "$T/gone" ]
session up target
check '3. dead link: y' asks 0 "$MENU" r 'Method [1/2] :' 1 '[y/n]' y
check '3. dead link: replaced' eval '[ ! -L "$UNIT" ] && same_file "$UNIT" "$T/unit" && missing "$T/gone"'
forget
mkdir -p "$(dirname "$DESK")"
ln -s "$T/gone" "$DESK"
check '3. dead link: removed' asks 0 "$MENU" d '[y/n]' y
check '3. dead link: no link is left' [ ! -L "$DESK" ]

echo '--- 4. removing, and an app from the config'
forget
session up target
check '4. register' asks 0 "$MENU" r 'Method [1/2] :' 1 '[y/n]' y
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
check '4. app named by the config' asks 0 "$MENU" r 'Method [1/2] :' 1 '[y/n]' y
check '4. the entry names the folder' grep -Fxq "ExecStart=$EXEC" "$UNIT"
forget

echo '--- 5. systemd reads the units'
# No running user manager is asked: HOME, XDG_* and the runtime dir are empty ones.
ANALYZE=$(command -v systemd-analyze)
RUN=$(mktemp -d /tmp/ab-XXXXXX) || exit 2   # short: systemd puts a socket in it
verify() {
    env -u DBUS_SESSION_BUS_ADDRESS XDG_RUNTIME_DIR="$RUN" "$ANALYZE" --user verify "$1" > "$T/verify" 2>&1 &&
        [ ! -s "$T/verify" ]
}
printf '[Service]\nExecStart=/bin/true\n' > "$T/plain.service"
printf '[Service]\nExecStart=/bin/true "open\n' > "$T/broken.service"
if [ -z "$ANALYZE" ]; then
    echo 'SKIP 5. units read by systemd (no systemd-analyze here)'
elif ! verify "$T/plain.service"; then
    echo "SKIP 5. units read by systemd (systemd-analyze does not verify a plain unit here: $(head -1 "$T/verify"))"
else
    check '5. a broken unit is not accepted' eval '! verify "$T/broken.service"'
    MAIN_APP=$APP
    session up target
    for name in 'a space' 'per%cent' 'dol$lar' 'quo"te' 'back\slash' 'all % $ " \ of them'; do
        APP="$T/apps/$name"
        mkdir -p "$APP"
        cp "$MAIN_APP/bin/player" "$APP/app"
        APP=$APP/app
        check "5. $name: register" asks 0 "$MENU" r 'Method [1/2] :' 1 '[y/n]' y
        unit=$(grep -Flx "X-AnchorBolt-App=$APP" "$XDG_CONFIG_HOME"/systemd/user/*.service)
        check "5. $name: systemd accepts the unit" verify "$unit"
        check "5. $name: status reads it back" runs 0 setup-autostart status -p "$APP"
        check "5. $name: not changed by hand, no difference" eval 'has "yes, systemd user unit" && hasnt "by hand" && hasnt "differs"'
    done
    APP=$MAIN_APP
fi
forget

echo '--- 6. the old name, and deploy'
for a in '' on off status --help 'on --desktop-file'; do
    # shellcheck disable=SC2086
    check "6. autostart $a: exit 1" runs 1 autostart $a
    check "6. autostart $a: the new name" has "'autostart' is now 'setup-autostart'. Nothing was done."
done
for a in on off --desktop-file; do
    check "6. setup-autostart $a: exit 1" runs 1 setup-autostart "$a" -p "$APP"
done
check '6. nothing written' missing "$XDG_CONFIG_HOME"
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
check '6. deploy without a flag or a terminal' runs 0 deploy --no-kiosk "file://$T/src/show" "$T/apps/show"
check '6. it names the command' eval 'has "anchorbolt setup-autostart -p" && missing "$XDG_CONFIG_HOME"'
mkdir -p "$XDG_CONFIG_HOME/systemd/user"
SHOW=$(python3 -I -c '
import sys
h = 1469598103934665603
for b in sys.argv[1].encode(): h = (h ^ b) * 1099511628211 % 2**64
print("anchorbolt-show-%08x.service" % (h % 2**32))' "$T/apps/show")
ln -s "$T/gone" "$XDG_CONFIG_HOME/systemd/user/$SHOW"
mkdir "$XDG_CONFIG_HOME/systemd/user/$SHOW.d"
printf '[Service]\n' > "$XDG_CONFIG_HOME/systemd/user/$SHOW.d/more.conf"
check '6. deploy --autostart asks nothing' runs 0 deploy --no-kiosk --autostart "file://$T/src/show" "$T/apps/show"
check '6. registered' eval 'has "Written and enabled." && ls "$XDG_CONFIG_HOME"/systemd/user/anchorbolt-show-*.service > /dev/null'
check '6. the plan names the dead link it replaces' has "replaces what is there now: a link to $T/gone, which is not there"
check '6. the plan names the drop-ins' has "$SHOW.d  (its drop-in files still apply)"
check '6. it names the command to change it' has "anchorbolt setup-autostart -p '$T/apps/show'"
check '6. deploy again: already registered' runs 0 deploy --no-kiosk --autostart "file://$T/src/show" "$T/apps/show"
check '6. it names status' has "anchorbolt setup-autostart status -p '$T/apps/show'"
check '6. nothing was started in the whole run' eval 'missing "$T/started" && missing "$T/app-ran"'

echo "$CHECKS checks, $FAILS failed"
[ "$FAILS" -eq 0 ]
