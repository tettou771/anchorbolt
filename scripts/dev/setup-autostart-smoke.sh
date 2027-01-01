#!/usr/bin/env bash
# setup-autostart smoke test (Linux): the state and the questions of
# `anchorbolt setup-autostart`, driven on a pseudo terminal (lib/pty-answers.py).
#
#   1. status and a run without a terminal: state only, nothing written.
#   2. Registering the unit and its desktop trigger; without systemd, a direct
#      entry. No method question, no default, nothing starts now.
#   3. The desktop trigger imports the display then restarts the unit; validation.
#   4. Half a pair, dead links, and files that are not ours.
#   5. Entries from earlier versions, their state and replacement.
#   6. Hand edits, hidden tokens, drop-ins, PATH differences and links.
#   7. Failed changes restore both names and the enabled state.
#   8. Removing; an app found only through "app" in the config of its folder.
#   9. Special characters: systemd, desktop validation, status and the trigger.
#  10. The old name, deploy --autostart, and the pair in `where`.
#
# Nothing of this user is touched: HOME and XDG_* are in a temp dir, and systemctl
# is a script that records its calls. Nothing listens and no app runs.
#
#   scripts/dev/setup-autostart-smoke.sh <path to anchorbolt binary>
#
# Needs python3 and git. Takes about 15 seconds. KEEP=1 keeps the temp dir.
#
# Checks that print a SKIP line where something is not there: desktop-file-validate
# reading the entries (3, 9), systemd-analyze reading the units (9), and the entries a
# released binary writes (5), which run only with ANCHORBOLT_0_13_0=<path to v0.13.0>.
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
trap '[ -z "$RUN" ] || rm -rf "${RUN:?}"; if [ "${KEEP:-0}" != 1 ]; then rm -rf "${T:?}"; fi' EXIT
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
hasnt() { [ -s "$T/out" ] && ! has "$1"; }
missing() { [ ! -e "$1" ] && [ ! -L "$1" ]; }
same_file() { [ -f "$1" ] && [ -f "$2" ] && cmp -s "$1" "$2"; }

# systemctl: one word per file in $T/fake, calls in $T/calls. A booted system
# need not have a user manager that answers yet.
cat > "$T/tools/systemctl" <<FAKE
#!/bin/sh
d=$T/fake
echo "\$*" >> "$T/calls"
if [ "\$1" = --version ]; then echo "systemd 255 (fake)"; exit 0; fi
if [ "\$1" = is-system-running ]; then
    if [ -e "\$d/booted" ] || [ -e "\$d/up" ]; then echo running; exit 0; fi
    echo offline; exit 1
fi
[ -e "\$d/up" ] || { echo "no user session" >&2; exit 1; }
unit="\$XDG_CONFIG_HOME/systemd/user/\$3"
wants="\$XDG_CONFIG_HOME/systemd/user/graphical-session.target.wants/\$3"
case "\$2 \$3" in
    show-environment*) exit 0 ;;
    "is-active graphical-session.target")
        if [ -e "\$d/target" ]; then echo active; else echo inactive; exit 3; fi ;;
    is-active*) if [ -e "\$d/running" ]; then echo active; else echo inactive; exit 3; fi ;;
    is-enabled*)
        if [ -L "\$wants" ]; then echo enabled
        elif [ ! -f "\$unit" ]; then echo not-found; exit 4
        elif [ -L "\$unit" ]; then echo linked; exit 1
        elif ! grep -q '^WantedBy=' "\$unit"; then echo static
        else echo disabled; exit 1; fi ;;
    enable*)
        if [ -e "\$d/enable-fails" ]; then echo "fake enable error" >&2; exit 1; fi
        grep -q '^WantedBy=' "\$unit" || exit 1
        mkdir -p "\$(dirname "\$wants")"
        ln -sf "\$(readlink -f "\$unit")" "\$wants" ;;
    disable*)
        if [ -e "\$d/disable-fails" ]; then echo "fake disable error" >&2; exit 1; fi
        [ -e "\$d/still-enabled" ] && exit 0
        rm -f "\$wants"
        [ ! -L "\$unit" ] || rm -f "\$unit"
        if [ -e "\$d/disable-fails-late" ]; then echo "fake late disable error" >&2; exit 1; fi ;;
    daemon-reload*)
        if [ -e "\$d/reload-fails" ]; then echo "fake reload error" >&2; exit 1; fi ;;
    import-environment*) [ ! -e "\$d/import-fails" ] || exit 1 ;;
    start*|restart*)
        echo "\$*" >> "$T/started"
        [ "\${ANCHORBOLT_SMOKE_TRIGGER:-0}" = 1 ] || echo "\$*" >> "$T/unexpected-started" ;;
    *) echo "unexpected systemctl call: \$*" >&2; exit 2 ;;
esac
exit 0
FAKE
chmod +x "$T/tools/systemctl"
export PATH=$T/tools:$PATH

session() {  # words: up booted target running, or a failure word
    rm -f "$T"/fake/*
    local w; for w in "$@"; do touch "$T/fake/$w"; done
}
forget() { rm -rf "${XDG_CONFIG_HOME:?}"; rm -f "$T/calls" "$T/started"; }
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
asks() { local want=$1; shift; ask "$@"; RC=$?; [ "$RC" = "$want" ] || { cat "$T/out"; echo "exit $RC, not $want"; return 1; }; [ -s "$T/out" ]; }
runs() { local want=$1; shift; quiet "$@"; RC=$?; [ "$RC" = "$want" ] || { cat "$T/out"; echo "exit $RC, not $want"; return 1; }; [ -s "$T/out" ]; }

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

WANTS=$(dirname "$UNIT")/graphical-session.target.wants/$NAME.service
TRIGGER="sh -c \"systemctl --user import-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP; exec systemctl --user restart $NAME.service\""
called() { grep -Fxq -- "--user $*" "$T/calls"; }
not_called() { [ -s "$T/calls" ] && ! grep -Eq -- "^--user $1( |$)" "$T/calls"; }
pair() {
    mkdir -p "$(dirname "$UNIT")" "$(dirname "$DESK")"
    cp "$T/unit" "$UNIT"
    cp "$T/trigger" "$DESK"
}
old_unit() {
    mkdir -p "$(dirname "$UNIT")" "$(dirname "$WANTS")"
    cp "$T/old-unit" "$UNIT"
    ln -s "$(readlink -f "$UNIT")" "$WANTS"
}
shown_before_question() {
    python3 -I - "$T/out" "$@" <<'PYSHOWN'
from pathlib import Path
import sys
out = Path(sys.argv[1]).read_text()
question = out.index('Register it this way? [y/n]')
for file in sys.argv[2:]:
    lines = Path(file).read_text().splitlines()
    assert lines
    content = ''.join('              ' + line + '\n' for line in lines)
    assert content in out[:question], file
PYSHOWN
}
trigger() {  # entry, unit name
    rm -f "$T/calls" "$T/started"
    # A broken registration must not turn this check into a real start.
    grep -Fxq "Exec=sh -c \"systemctl --user import-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP; exec systemctl --user restart $2\"" "$1" || return 1
    ANCHORBOLT_SMOKE_TRIGGER=1 WAYLAND_DISPLAY=wayland-smoke \
        python3 -I "$SDIR/lib/desktop-exec.py" "$1" > "$T/trigger-out" 2>&1 || return 1
    printf '%s\n' '--user import-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP' \
        "--user restart $2" > "$T/expected-calls"
    printf '%s\n' "--user restart $2" > "$T/expected-started"
    same_file "$T/calls" "$T/expected-calls" && same_file "$T/started" "$T/expected-started"
}
VALIDATE=$(command -v desktop-file-validate || :)
validate() {
    if [ -z "$VALIDATE" ]; then
        echo "SKIP $1 (no desktop-file-validate here)"
    else
        check "$1" "$VALIDATE" "$2"
    fi
}

echo '--- 1. state only'
session up target
check '1. status without an entry: exit 0' runs 0 setup-autostart status -p "$APP"
check '1. it says no' has 'registered   no  (only entries written by this command are looked at)'
check '1. it names both files' eval 'has "$UNIT" && has "$DESK"'
check '1. nothing written by status' missing "$XDG_CONFIG_HOME"
check '1. no terminal: exit 1' runs 1 setup-autostart -p "$APP"
check '1. no terminal: the command to run' has "anchorbolt setup-autostart -p '$APP'"
for empty in '-p' '--path' 'status -p' 'status --path'; do
    # shellcheck disable=SC2086
    check "1. empty $empty: exit 1" runs 1 setup-autostart $empty ''
    check "1. empty $empty: needs a value" [ "$(cat "$T/out")" = "anchorbolt setup-autostart: ${empty#status } needs a value" ]
done
runs 0 setup-autostart status -p "$APP"
cp "$T/out" "$T/status-folder"
for dot in . ./ ''; do
    (cd "$APP" && runs 0 setup-autostart status ${dot:+-p "$dot"})
    check "1. status in the app's folder, -p ${dot:-not given}: as -p with the whole path" same_file "$T/out" "$T/status-folder"
done
check '1. nothing was written' missing "$XDG_CONFIG_HOME"

echo '--- 2. registering'
check '2. no default at either question' asks 0 "$MENU" '' "$MENU" r '[y/n]' '' '[y/n]' n
check '2. no method question' hasnt 'Method [1/2]'
check '2. n writes nothing' eval 'has "Nothing changed." && missing "$XDG_CONFIG_HOME"'
check '2. quit' asks 0 "$MENU" q
check '2. end of input' asks 0 "$MENU" ^D
check '2. still nothing written' missing "$XDG_CONFIG_HOME"
check '2. register the pair' asks 0 "$MENU" r '[y/n]' y
check '2. both names in the plan' eval 'has "writes    $UNIT  (new file)" && has "writes    $DESK  (new file)"'
check '2. both whole files before the question' shown_before_question "$DESK" "$UNIT"
check '2. the unit runs start -p' grep -Fxq "ExecStart=$EXEC" "$UNIT"
check '2. exact trigger command' grep -Fxq "Exec=$TRIGGER" "$DESK"
check '2. no Path or X-systemd-skip in the trigger' eval '[ -s "$DESK" ] && ! grep -Eq "^(Path|X-systemd-skip)=" "$DESK"'
check '2. no dollar or single quote in Exec' python3 -I -c \
    'import sys; lines=[l for l in open(sys.argv[1]) if l.startswith("Exec=")]; assert len(lines)==1 and "$" not in lines[0] and chr(39) not in lines[0]' "$DESK"
check '2. no Install section' eval '[ -s "$UNIT" ] && ! grep -Fxq "[Install]" "$UNIT"'
check '2. daemon-reload, never enable' eval 'called daemon-reload && not_called enable'
check '2. nothing is started' eval 'missing "$T/started" && missing "$T/app-ran"'
cp "$UNIT" "$T/unit"
cp "$DESK" "$T/trigger"
session up target running
check '2. status: exit 0' runs 0 setup-autostart status -p "$APP"
check '2. status: registered pair and paths' eval 'has "registered   yes: at login a desktop entry starts a systemd user unit" && has "$UNIT" && has "$DESK"'
check '2. status: command and directory' eval 'has "command      $EXEC" && has "directory    $APP"'
check '2. status: PATH' has "PATH         $PATH"
check '2. status: config' has "config       $APP/anchorbolt.json  (found)"
check '2. status: refusals' has 'refusal settings in it now: denyCall'
check '2. status: running' has 'state        running now'
check '2. status: static explained' has 'is-enabled says "static": the desktop entry starts it, not a target'
check '2. status: neither not enabled nor differs' eval 'hasnt "not enabled" && hasnt differs'
check '2. status: how to stop it' has "systemctl --user stop $NAME.service"
session up
check '2. status: exit 0 when not running' runs 0 setup-autostart status -p "$APP"
check '2. status: not running' has 'state        not running (inactive)'
check '2. again' asks 0 "$MENU" r
check '2. again: already registered, same files' eval 'has "Already registered; nothing to change." && same_file "$UNIT" "$T/unit" && same_file "$DESK" "$T/trigger"'
for display in desktop ssh; do
    if [ "$display" = desktop ]; then export DISPLAY=:99; unset SSH_CONNECTION
    else unset DISPLAY; export SSH_CONNECTION='192.0.2.1 1 192.0.2.2 22'; fi
    for target in active inactive; do
        forget
        session up
        [ "$target" != active ] || touch "$T/fake/target"
        check "2. $display, target $target: register" asks 0 "$MENU" r '[y/n]' y
        check "2. $display, target $target: identical pair, no method" eval 'same_file "$UNIT" "$T/unit" && same_file "$DESK" "$T/trigger" && hasnt "Method [1/2]"'
    done
done
unset DISPLAY SSH_CONNECTION
forget
session booted
check '2. booted, no user manager: register' asks 0 "$MENU" r '[y/n]' y
check '2. booted: identical pair' eval 'same_file "$UNIT" "$T/unit" && same_file "$DESK" "$T/trigger"'
check '2. booted: says not reloaded, no reload failure' eval 'has "could not be asked to reload" && hasnt "daemon-reload failed" && not_called daemon-reload'
forget
session
check '2. no systemd: register' asks 0 "$MENU" r '[y/n]' y
check '2. no systemd: direct entry only' eval '[ -f "$DESK" ] && missing "$UNIT" && grep -Fxq "Exec=$EXEC" "$DESK"'
check '2. no systemd: no recovery after an error' has 'If it ends with an error, nothing starts it again.'
check '2. no systemd: status' runs 0 setup-autostart status -p "$APP"
check '2. no systemd: registered' has 'registered   yes: this Linux runs no systemd'
cp "$DESK" "$T/desk"

echo '--- 3. the trigger'
check '3. parser: string escapes, quotes, literal percent and bad input' python3 -I - "$SDIR/lib/desktop-exec.py" <<'PYPARSER'
import runpy
import sys
parse = runpy.run_path(sys.argv[1])['arguments']
assert parse(r'''echo "a\sb" "100%%" "quo\\"te" "back\\\\slash" "\\$x" "a'b"''') == [
    'echo', 'a b', '100%', 'quo"te', 'back\\slash', '$x', "a'b"]
for bad in ['', "echo 'single quotes'", 'echo "open', r'echo "bad\q"', 'echo %f']:
    try:
        parse(bad)
    except ValueError:
        continue
    raise AssertionError('accepted ' + repr(bad))
PYPARSER
forget
session up
pair
check '3. import, then restart, with exact arguments and no other call' trigger "$DESK" "$NAME.service"
touch "$T/fake/import-fails"
check '3. import fails: restart still runs' trigger "$DESK" "$NAME.service"
validate '3. desktop validator accepts the trigger' "$DESK"
cp "$T/desk" "$T/direct.desktop"
validate '3. desktop validator accepts the direct entry' "$T/direct.desktop"
printf '[Desktop Entry]\nType=NotAType\nName=Broken\nExec=sh "open\n' > "$T/broken.desktop"
if [ -n "$VALIDATE" ]; then
    check '3. desktop validator rejects a broken entry' eval '! "$VALIDATE" "$T/broken.desktop" > "$T/validate" 2>&1 && [ -s "$T/validate" ]'
else
    echo 'SKIP 3. broken entry (no desktop-file-validate here)'
fi
rm -f "$T/started"

echo '--- 4. half a pair'
for half in unit desktop dead-unit; do
    forget
    session up
    pair
    case "$half" in
        unit) rm "$DESK"; reason='without the desktop entry nothing starts the unit at login' ;;
        desktop) rm "$UNIT"; reason='without the unit the desktop entry has nothing to start' ;;
        dead-unit) rm "$UNIT"; ln -s "$T/gone" "$UNIT"; reason='without the unit the desktop entry has nothing to start' ;;
    esac
    check "4. $half: status" runs 0 setup-autostart status -p "$APP"
    check "4. $half: half registered, reason" has "registered   half: $reason"
    if [ "$half" = dead-unit ]; then
        check '4. dead unit: link named' has "a link to $T/gone, which is not there"
    fi
    check "4. $half: completes" asks 0 "$MENU" r '[y/n]' y
    check "4. $half: identical pair" eval 'same_file "$UNIT" "$T/unit" && same_file "$DESK" "$T/trigger" && [ ! -L "$UNIT" ]'
done
for foreign in unit desktop; do
    forget
    pair
    if [ "$foreign" = unit ]; then other=$UNIT; own=$DESK; else other=$DESK; own=$UNIT; fi
    printf '# Not an AnchorBolt entry\n' > "$other"
    cp "$other" "$T/foreign"
    cp "$own" "$T/own"
    check "4. foreign $foreign: status" runs 0 setup-autostart status -p "$APP"
    check "4. foreign $foreign: half, not ours" eval 'has "registered   half:" && has "not ours     $other"'
    check "4. foreign $foreign: cannot register" asks 1 "$MENU" r
    check "4. foreign $foreign: nothing changed" eval 'has "Nothing changed." && same_file "$other" "$T/foreign" && same_file "$own" "$T/own"'
    check "4. foreign $foreign: remove only ours" asks 0 "$MENU" d '[y/n]' y
    check "4. foreign $foreign: left alone" eval 'same_file "$other" "$T/foreign" && missing "$own"'
done

echo '--- 5. entries from earlier versions'
# Released entries relied on the target or ran start directly from the desktop.
{
    printf "%s\n" "# Written by 'anchorbolt autostart on'; 'anchorbolt autostart off' removes it."
    sed '1d; s/# The desktop entry of the same name starts this unit at login./# The app needs the desktop session: start with it, stop with it./' "$T/unit"
    printf '\n[Install]\nWantedBy=graphical-session.target\n'
} > "$T/old-unit"
sed "1s/.*/# Written by 'anchorbolt autostart on'; 'anchorbolt autostart off' removes it./" "$T/desk" > "$T/old-desk"
forget
old_unit
for verdict in starts no-target unknown disabled; do
    session up
    case "$verdict" in
        starts) touch "$T/fake/target"; text='starts on this desktop' ;;
        no-target) export DISPLAY=:99; text='would not start on this desktop: graphical-session.target is not active' ;;
        unknown) unset DISPLAY; text='cannot be told from this terminal' ;;
        disabled) rm "$WANTS"; text='not enabled: nothing starts it' ;;
    esac
    check "5. old unit, $verdict: status" runs 0 setup-autostart status -p "$APP"
    check "5. old unit, $verdict: verdict" eval 'has "registered   the old way:" && has "at login     $text"'
done
for old in unit desktop both; do
    forget
    session up target
    if [ "$old" != desktop ]; then old_unit; fi
    if [ "$old" != unit ]; then mkdir -p "$(dirname "$DESK")"; cp "$T/old-desk" "$DESK"; fi
    check "5. old $old: status" runs 0 setup-autostart status -p "$APP"
    check "5. old $old: old way" has 'registered   the old way:'
    if [ "$old" != unit ]; then check "5. old $old: direct entry verdict" has 'the desktop starts it, and nothing starts it again after an error'; fi
    check "5. old $old: n" asks 0 "$MENU" r '[y/n]' n
    if [ "$old" != desktop ]; then
        check "5. old $old: unit and enabled link unchanged" eval 'same_file "$UNIT" "$T/old-unit" && [ "$(readlink "$WANTS")" = "$UNIT" ]'
    else check '5. old desktop: no unit written' missing "$UNIT"; fi
    if [ "$old" != unit ]; then check "5. old $old: desktop unchanged" same_file "$DESK" "$T/old-desk"
    else check '5. old unit: no desktop written' missing "$DESK"; fi
    check "5. old $old: y" asks 0 "$MENU" r '[y/n]' y
    check "5. old $old: pair, no enabled link" eval 'same_file "$UNIT" "$T/unit" && same_file "$DESK" "$T/trigger" && missing "$WANTS"'
    if [ "$old" != desktop ]; then
        check "5. old $old: disable called and named" eval 'called disable "$NAME.service" && has "disables  $NAME.service" && has "replaces  $UNIT"'
    fi
    if [ "$old" != unit ]; then check "5. old $old: replaced desktop named" has "replaces  $DESK"; fi
done
if [ -n "${ANCHORBOLT_0_13_0:-}" ]; then
    for old in unit desktop; do
        forget
        session up target
        args=()
        [ "$old" != desktop ] || args+=(--desktop-file)
        check "5. v0.13.0 writes $old" "$ANCHORBOLT_0_13_0" autostart on -p "$APP" "${args[@]}"
        check "5. v0.13.0 $old: status" runs 0 setup-autostart status -p "$APP"
        check "5. v0.13.0 $old: old way" has 'registered   the old way:'
        check "5. v0.13.0 $old: replace" asks 0 "$MENU" r '[y/n]' y
        check "5. v0.13.0 $old: pair, no enabled link" eval 'same_file "$UNIT" "$T/unit" && same_file "$DESK" "$T/trigger" && missing "$WANTS"'
    done
else
    echo 'SKIP 5. entries written by a released v0.13.0 (ANCHORBOLT_0_13_0 is not set)'
fi
forget
pair
mkdir -p "$(dirname "$WANTS")"
ln -s "$UNIT" "$WANTS"
check '5. pair also enabled: status' runs 0 setup-autostart status -p "$APP"
check '5. pair also enabled: said' has 'it is also started by graphical-session.target'
check '5. pair also enabled: register again' asks 0 "$MENU" r '[y/n]' y
check '5. pair also enabled: disable called, pair kept' eval 'called disable "$NAME.service" && missing "$WANTS" && same_file "$UNIT" "$T/unit" && same_file "$DESK" "$T/trigger"'

echo '--- 6. hand edits, tokens, drop-ins and links'
forget
session
mkdir -p "$(dirname "$DESK")"
cp "$T/desk" "$DESK"
check '6. old comment: no other difference on a system without systemd' runs 0 setup-autostart status -p "$APP"
cp "$T/old-desk" "$DESK"
check '6. old comment: already registered' asks 0 "$MENU" r
check '6. old comment: kept' eval 'has "Already registered; nothing to change." && same_file "$DESK" "$T/old-desk" && hasnt differs && hasnt "by hand"'
sed "s/^Exec=.*/& --no-screenshots --deny-call --port 4000/" "$T/desk" > "$DESK"
cp "$DESK" "$T/edited"
check '6. changed by hand: n' asks 0 "$MENU" s "$MENU" r '[y/n]' n
check '6. changed by hand: the state' has 'changed by hand (the command line differs)'
check '6. changed by hand: now' has "now  $EXEC --no-screenshots --deny-call --port 4000"
check '6. changed by hand: new' has "new  $EXEC"
check '6. changed by hand: an option with its key' has \
    "drops     --no-screenshots  (to keep it, write \"noScreenshots\": true in"
check '6. changed by hand: an option the config has is not lost' hasnt 'drops     --deny-call'
check '6. changed by hand: another option' has 'drops     --port 4000'
check '6. changed by hand: what y loses' has 'The changes made by hand are lost. Register it this way? [y/n]'
check '6. changed by hand: kept after n' same_file "$DESK" "$T/edited"
check '6. changed by hand: y' asks 0 "$MENU" r '[y/n]' y
check '6. changed by hand: replaced' same_file "$DESK" "$T/desk"

forget
session up target
pair
sed 's/^Environment=.*/Environment="PATH=\/elsewhere\/bin"/' "$T/unit" > "$UNIT"
cp "$UNIT" "$T/path"
check '6. only PATH differs: status' runs 0 setup-autostart status -p "$APP"
check '6. only PATH differs: no difference said' eval 'has "PATH         /elsewhere/bin" && hasnt differs && hasnt Environment && hasnt "by hand"'
check '6. only PATH differs: no terminal' runs 1 setup-autostart -p "$APP"
check '6. only PATH differs: not said there either' eval 'hasnt differs && hasnt Environment'
check '6. only PATH differs: registering again' asks 0 "$MENU" r '[y/n]' n
check '6. only PATH differs: shown before the question' eval \
    'hasnt differs && has "now  \"PATH=/elsewhere/bin\"" && grep -Fq "new  \"PATH=$T/tools:" "$T/out" && same_file "$UNIT" "$T/path"'
sed 's/^Restart=.*/Restart=always/' "$T/path" > "$UNIT"
check '6. PATH and another line: status' runs 0 setup-autostart status -p "$APP"
check '6. PATH and another line: only the other one' eval 'has differs && has "now  always" && hasnt Environment'
sed '/^Environment=/d' "$T/unit" > "$UNIT"
check '6. no PATH line at all: status' runs 0 setup-autostart status -p "$APP"
check '6. no PATH line at all: a difference' eval 'has differs && has "now  (not there)"'
forget
session up target
SECRET=tc-0123456789abcdef
pair
sed "s/^ExecStart=.*/& --token $SECRET --pair $SECRET/; s/^Type=.*/&\nEnvironment=\"API_KEY=$SECRET x\" B=$SECRET\nExecStartPre=\/bin\/x \\\\\n  --token \\\\\n  $SECRET/" "$T/unit" > "$UNIT"
check '6. the fixture has the token' [ "$(grep -Fc "$SECRET" "$UNIT")" = 3 ]
check '6. token: status' runs 0 setup-autostart status -p "$APP"
check '6. token: not in status' eval 'hasnt "$SECRET" && has "$EXEC --token *** --pair ***"'
check '6. token: nor in the values of the environment' has 'now  "API_KEY=***" B=***'
check '6. token: no terminal' runs 1 setup-autostart -p "$APP"
check '6. token: not there either' hasnt "$SECRET"
check '6. token: registering again' asks 0 "$MENU" r '[y/n]' n
check '6. token: not in the plan' eval 'hasnt "$SECRET" && has "drops     --token *** --pair ***"'
check '6. token: show the file' asks 0 "$MENU" s "$MENU" q
check '6. token: shown as it is, and announced' eval 'has "$SECRET" && has "a token in it is not hidden here"'
forget

mkdir -p "$UNIT.d"; printf '[Service]\n' > "$UNIT.d/more.conf"
check '6. drop-ins left from before: n' asks 0 "$MENU" r '[y/n]' n
check '6. drop-ins left from before: in the plan' has "leaves    $UNIT.d  (its drop-in files still apply)"
forget

pair
mkdir -p "$UNIT.d"; printf '[Service]\n' > "$UNIT.d/more.conf"
check '6. drop-in: shown' asks 0 "$MENU" s "$MENU" q
check '6. drop-in: named' eval 'has "changed by hand (it has drop-in files)" && has "$UNIT.d/more.conf"'
rm -r "${UNIT:?}.d"
sed 's/; exec systemctl/; systemctl/' "$T/trigger" > "$DESK"
check '6. edited trigger: status' runs 0 setup-autostart status -p "$APP"
check '6. edited trigger: command line differs' has 'changed by hand (the command line differs)'
forget
pair
sed 's/^RestartSec=.*/RestartSec=1/' "$T/unit" > "$T/before"
cp "$T/before" "$T/elsewhere.service"
rm "$UNIT"
ln -s "$T/elsewhere.service" "$UNIT"
check '6. link: status' runs 0 setup-autostart status -p "$APP"
check '6. link: said' has "a link to $T/elsewhere.service"
session up reload-fails
check '6. link: reload fails' asks 1 "$MENU" r '[y/n]' y
check '6. link: in the plan' has 'the link is replaced, that file stays'
check '6. link: put back as a link, target unchanged' eval '[ "$(readlink "$UNIT")" = "$T/elsewhere.service" ] && same_file "$T/elsewhere.service" "$T/before"'
session up
check '6. link: y' asks 0 "$MENU" r '[y/n]' y
check '6. link: replaced, its file stays' eval '[ ! -L "$UNIT" ] && same_file "$UNIT" "$T/unit" && same_file "$T/elsewhere.service" "$T/before"'
rm "$UNIT"
ln -s "$T/gone" "$UNIT"
check '6. dead link: status' runs 0 setup-autostart status -p "$APP"
check '6. dead link: said' eval 'has "registered   half:" && has "a link to $T/gone, which is not there"'
check '6. dead link: n' asks 0 "$MENU" r '[y/n]' n
check '6. dead link: kept, and in the plan' eval '[ -L "$UNIT" ] && [ "$(grep -Fc "a link to $T/gone" "$T/out")" = 2 ]'
session up reload-fails
check '6. dead link: reload fails' asks 1 "$MENU" r '[y/n]' y
check '6. dead link: put back' [ "$(readlink "$UNIT")" = "$T/gone" ]
session up
check '6. dead link: y' asks 0 "$MENU" r '[y/n]' y
check '6. dead link: replaced' eval '[ ! -L "$UNIT" ] && same_file "$UNIT" "$T/unit" && missing "$T/gone"'
forget
mkdir -p "$(dirname "$DESK")"
ln -s "$T/gone" "$DESK"
check '6. dead desktop link: removed' asks 0 "$MENU" d '[y/n]' y
check '6. dead desktop link: no link is left' missing "$DESK"

echo '--- 7. failures, all or nothing'
rollback_message() {  # file, exact verdict
    python3 -I - "$T/out" "$1" "$2" <<'PYMESSAGE'
from pathlib import Path
import sys
out = Path(sys.argv[1]).read_text()
assert sys.argv[2] + '\n  ' + sys.argv[3] + '\n' in out
PYMESSAGE
}
for before in absent old linked; do
    for fault in disable-fails disable-fails-late still-enabled reload-fails desktop-directory; do
        # With no unit there is nothing to disable, so nothing fails.
        case "$before $fault" in 'absent disable'*|'absent still'*) continue ;; esac
        forget
        session up "$fault"
        cp "$T/old-unit" "$T/elsewhere.service"
        if [ "$before" != absent ]; then
            old_unit
            if [ "$before" = linked ]; then
                rm "$UNIT" "$WANTS"
                ln -s "$T/elsewhere.service" "$UNIT"
                ln -s "$T/elsewhere.service" "$WANTS"
            fi
        fi
        if [ "$fault" = desktop-directory ]; then
            mkdir -p "$XDG_CONFIG_HOME"
            printf 'not a directory\n' > "$XDG_CONFIG_HOME/autostart"
        fi
        label="7. $before, $fault"
        check "$label: exit 1" asks 1 "$MENU" r '[y/n]' y
        cp "$T/out" "$T/failure-$before-$fault"
        check "$label: desktop still absent" missing "$DESK"
        case "$before" in
            absent)
                check "$label: unit and enabled link still absent" eval 'missing "$UNIT" && missing "$WANTS"' ;;
            old)
                check "$label: unit bytes and enabled link restored" eval '[ ! -L "$UNIT" ] && same_file "$UNIT" "$T/old-unit" && [ "$(readlink "$WANTS")" = "$UNIT" ]' ;;
            linked)
                check "$label: both link targets restored" eval '[ "$(readlink "$UNIT")" = "$T/elsewhere.service" ] && [ "$(readlink "$WANTS")" = "$T/elsewhere.service" ]' ;;
        esac
        check "$label: file elsewhere unchanged" same_file "$T/elsewhere.service" "$T/old-unit"
        if [ "$fault" = desktop-directory ]; then
            check "$label: obstruction unchanged" eval '[ "$(cat "$XDG_CONFIG_HOME/autostart")" = "not a directory" ]'
        fi
        desk_message='is as it was.'
        unit_message='is as it was.'
        case "$fault" in
            reload-fails|still-enabled)
                desk_message='is removed again.'
                if [ "$before" = absent ]; then unit_message='is removed again.'
                else unit_message='is put back as it was.'; fi ;;
            disable-fails-late|desktop-directory)
                [ "$before" != linked ] || unit_message='is put back as it was.' ;;
        esac
        check "$label: true desktop message" rollback_message "$DESK" "$desk_message"
        check "$label: true unit message" rollback_message "$UNIT" "$unit_message"
    done
done
for before in old linked; do
    forget
    session up disable-fails-late enable-fails
    old_unit
    cp "$T/old-unit" "$T/elsewhere.service"
    if [ "$before" = linked ]; then
        rm "$UNIT" "$WANTS"
        ln -s "$T/elsewhere.service" "$UNIT"
        ln -s "$T/elsewhere.service" "$WANTS"
    fi
    check "7. $before, cannot re-enable: exit 1" asks 1 "$MENU" r '[y/n]' y
    check "7. $before, cannot re-enable: said, with command" eval 'has "The unit was enabled before and is not enabled now." && has "systemctl --user enable $NAME.service" && called enable "$NAME.service" && missing "$WANTS"'
    check "7. $before, cannot re-enable: file bytes restored, no desktop" eval 'same_file "$UNIT" "$T/old-unit" && missing "$DESK" && same_file "$T/elsewhere.service" "$T/old-unit"'
    check "7. $before, cannot re-enable: true desktop message" rollback_message "$DESK" 'is as it was.'
    if [ "$before" = linked ]; then
        check '7. cannot re-enable: unit link restored' [ "$(readlink "$UNIT")" = "$T/elsewhere.service" ]
        check '7. cannot re-enable: true link message' rollback_message "$UNIT" 'is put back as it was.'
    else
        check '7. cannot re-enable: true unit message' rollback_message "$UNIT" 'is as it was.'
    fi
done

echo '--- 8. removing, and an app from the config'
forget
session up target
check '8. register' asks 0 "$MENU" r '[y/n]' y
check '8. remove, n, Enter asks again' asks 0 "$MENU" d '[y/n]' '' '[y/n]' n
check '8. both deletions named, files kept' eval 'has "deletes   $UNIT" && has "deletes   $DESK" && same_file "$UNIT" "$T/unit" && same_file "$DESK" "$T/trigger"'
check '8. static pair: no disable named or called' eval 'hasnt "disables  " && not_called disable'
touch "$T/fake/running"
mv "$APP/bin/myApp" "$T/myApp.away"
check '8. no app there: remove both with one yes' asks 0 "$MENU" d '[y/n]' y
check '8. the running start is named' has "systemctl --user stop $NAME.service"
check '8. both removed, no disable, nothing stopped or started' eval 'has "Removed." && hasnt "disables  " && missing "$UNIT" && missing "$DESK" && not_called disable && not_called stop && missing "$T/started"'
check '8. no app and no entry: exit 1' asks 1
check '8. it lists where it looked' has "$APP/bin/myApp"
mv "$T/myApp.away" "$APP/bin/player"
printf '{"app":"bin/player"}\n' > "$APP/anchorbolt.json"
check '8. app named by the config' asks 0 "$MENU" r '[y/n]' y
check '8. the entry names the folder' grep -Fxq "ExecStart=$EXEC" "$UNIT"
for remove in enabled old-disabled; do
    forget
    session up
    if [ "$remove" = enabled ]; then
        pair
        mkdir -p "$(dirname "$WANTS")"; ln -s "$UNIT" "$WANTS"
    else old_unit; rm "$WANTS"; fi
    check "8. $remove: remove" asks 0 "$MENU" d '[y/n]' y
    check "8. $remove: disable named and called, all gone" eval 'has "disables  $NAME.service" && called disable "$NAME.service" && missing "$UNIT" && missing "$DESK" && missing "$WANTS"'
done
forget

echo '--- 9. special characters'
# No running user manager is asked: HOME, XDG_* and the runtime dir are empty ones.
ANALYZE=$(command -v systemd-analyze || :)
RUN=$(mktemp -d "${TMPDIR:-/tmp}/ab-XXXXXX") || exit 2
verify() (
    # The socket path must stay short even under a long TMPDIR.
    exec 9< "$RUN"
    env -u DBUS_SESSION_BUS_ADDRESS XDG_RUNTIME_DIR=/proc/self/fd/9 "$ANALYZE" --user verify "$1" > "$T/verify" 2>&1 &&
        [ ! -s "$T/verify" ]
)
printf '[Service]\nExecStart=/bin/true\n' > "$T/plain.service"
printf '[Service]\nExecStart=/bin/true "open\n' > "$T/broken.service"
CAN_VERIFY=0
if [ -z "$ANALYZE" ]; then
    echo 'SKIP 9. units read by systemd (no systemd-analyze here)'
elif ! verify "$T/plain.service"; then
    echo "SKIP 9. units read by systemd (systemd-analyze does not verify a plain unit here: $(head -1 "$T/verify"))"
else
    CAN_VERIFY=1
    check '9. a broken unit is not accepted' eval '! verify "$T/broken.service" && [ -s "$T/verify" ]'
fi
MAIN_APP=$APP
session up target
for name in 'a space' 'per%cent' 'dol$lar' 'quo"te' 'back\slash' 'all % $ " \ of them'; do
    APP="$T/apps/$name"
    mkdir -p "$APP"
    cp "$MAIN_APP/bin/player" "$APP/app"
    APP=$APP/app
    check "9. $name: register" asks 0 "$MENU" r '[y/n]' y
    unit=$(grep -Flx "X-AnchorBolt-App=$APP" "$XDG_CONFIG_HOME"/systemd/user/*.service)
    desk=$(grep -Flx "X-AnchorBolt-App=$APP" "$XDG_CONFIG_HOME"/autostart/*.desktop)
    if [ "$CAN_VERIFY" = 1 ]; then check "9. $name: systemd accepts the unit" verify "$unit"; fi
    check "9. $name: status reads it back" runs 0 setup-autostart status -p "$APP"
    check "9. $name: not changed by hand, no difference" eval 'has "registered   yes:" && hasnt "by hand" && hasnt "differs"'
    validate "9. $name: desktop validator accepts the entry" "$desk"
    check "9. $name: trigger calls in order" trigger "$desk" "$(basename "$unit")"
    rm -f "$T/started"
done
APP=$MAIN_APP
forget

echo '--- 10. the old name, deploy and where'
for a in '' on off status --help 'on --desktop-file'; do
    # shellcheck disable=SC2086
    check "10. autostart $a: exit 1" runs 1 autostart $a
    check "10. autostart $a: the new name" has "'autostart' is now 'setup-autostart'. Nothing was done."
done
for a in on off --desktop-file; do
    check "10. setup-autostart $a: exit 1" runs 1 setup-autostart "$a" -p "$APP"
done
check '10. nothing written' missing "$XDG_CONFIG_HOME"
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
check '10. deploy without a flag or a terminal' runs 0 deploy --no-kiosk "file://$T/src/show" "$T/apps/show"
check '10. it names the command' eval 'has "anchorbolt setup-autostart -p" && missing "$XDG_CONFIG_HOME"'
SHOW=$(python3 -I -c '
import sys
h = 1469598103934665603
for b in sys.argv[1].encode(): h = (h ^ b) * 1099511628211 % 2**64
print("anchorbolt-show-%08x" % (h % 2**32))' "$T/apps/show")
UNIT=$XDG_CONFIG_HOME/systemd/user/$SHOW.service
DESK=$XDG_CONFIG_HOME/autostart/$SHOW.desktop
WANTS=$(dirname "$UNIT")/graphical-session.target.wants/$SHOW.service
mkdir -p "$UNIT.d"
printf '[Service]\n' > "$UNIT.d/more.conf"
ln -s "$T/gone" "$UNIT"
check '10. deploy --autostart asks nothing' runs 0 deploy --no-kiosk --autostart "file://$T/src/show" "$T/apps/show"
check '10. registered pair' eval 'has "Registered." && [ -f "$UNIT" ] && [ ! -L "$UNIT" ] && [ -f "$DESK" ]'
check '10. plan names the dead link' has "replaces a link to $T/gone, which is not there"
check '10. plan names the drop-ins' has "$SHOW.service.d  (its drop-in files still apply)"
check '10. command to change it' has "anchorbolt setup-autostart -p '$T/apps/show'"
cp "$UNIT" "$T/show-unit"
cp "$DESK" "$T/show-desk"
check '10. where: exit 0' runs 0 where
check '10. where: pair is one item, with both paths' eval '[ "$(grep -Fxc "  app: $T/apps/show" "$T/out")" = 1 ] && has "$UNIT" && has "$DESK"'
for existing in pair half-unit half-desktop old-unit old-desktop foreign; do
    forget
    mkdir -p "$(dirname "$UNIT")" "$(dirname "$DESK")"
    case "$existing" in
        pair) cp "$T/show-unit" "$UNIT"; cp "$T/show-desk" "$DESK" ;;
        half-unit) cp "$T/show-unit" "$UNIT" ;;
        half-desktop) cp "$T/show-desk" "$DESK" ;;
        old-unit)
            cp "$T/show-unit" "$UNIT"
            printf '\n[Install]\nWantedBy=graphical-session.target\n' >> "$UNIT"
            mkdir -p "$(dirname "$WANTS")"; ln -s "$UNIT" "$WANTS" ;;
        old-desktop)
            sed "s|$APP|$T/apps/show|g; s/myApp/show/g" "$T/old-desk" > "$DESK" ;;
        foreign) printf '[Service]\nExecStart=/bin/true\n' > "$UNIT" ;;
    esac
    cp -a "$XDG_CONFIG_HOME" "$T/deploy-before"
    want=0
    [ "$existing" != foreign ] || want=1
    check "10. deploy, $existing: exit $want" runs "$want" deploy --no-kiosk --autostart "file://$T/src/show" "$T/apps/show"
    check "10. deploy, $existing: unchanged bytes and links" diff -r --no-dereference "$T/deploy-before" "$XDG_CONFIG_HOME"
    case "$existing" in
        pair) text='Autostart is already registered'; command="anchorbolt setup-autostart status -p '$T/apps/show'" ;;
        half-*) text='Autostart is half registered'; command="anchorbolt setup-autostart -p '$T/apps/show'" ;;
        old-*) text='Autostart is registered the old way'; command="anchorbolt setup-autostart -p '$T/apps/show'" ;;
        foreign) text='not ours'; command='Nothing registered; move the file away or rename it first.' ;;
    esac
    check "10. deploy, $existing: says what is there and what to do" eval 'has "$text" && has "$command"'
    if [ "$existing" = foreign ]; then
        check '10. deploy, foreign without --autostart: exit 0' runs 0 deploy --no-kiosk "file://$T/src/show" "$T/apps/show"
        check '10. deploy, foreign without --autostart: unchanged' diff -r --no-dereference "$T/deploy-before" "$XDG_CONFIG_HOME"
    fi
    rm -rf "${T:?}/deploy-before"
done
check '10. nothing started by registration, removal or deploy' eval 'missing "$T/started" && missing "$T/unexpected-started" && missing "$T/app-ran"'

[ "${KEEP:-0}" != 1 ] || echo "kept $T"
echo "$CHECKS checks, $FAILS failed"
[ "$FAILS" -eq 0 ]
