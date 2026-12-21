#!/usr/bin/env bash
# =============================================================================
# AnchorBolt installer (Linux, Debian/Ubuntu)
#
#   curl -fsSL https://raw.githubusercontent.com/tettou771/anchorbolt/main/scripts/install.sh | bash
#   wget -qO- https://raw.githubusercontent.com/tettou771/anchorbolt/main/scripts/install.sh | bash
#
# Builds everything from source in your home directory:
#   1. checks for git / curl / a C++ compiler and offers to install what is missing
#   2. clones TrussC and builds trusscli            (skipped if trusscli is on PATH)
#   3. clones anchorbolt and builds its venue project (venue/) with trusscli;
#      the fleet server (server/, anchorbolt-server) is not built
#   4. links both commands into ~/.local/bin
#
# sudo is used only to install system packages. Pass -y (or ANCHORBOLT_YES=1)
# to answer yes to every question.
#
# Environment:
#   ANCHORBOLT_HOME   where the sources live (default ~/.local/share/anchorbolt)
#   ANCHORBOLT_REPO   anchorbolt repository   (default https://github.com/tettou771/anchorbolt)
#   ANCHORBOLT_REF    branch / tag to build    (default main)
#   TRUSSC_REPO       TrussC repository       (default https://github.com/TrussC-org/TrussC)
#   TRUSSC_REF        branch / tag to build    (default main)
# =============================================================================
set -euo pipefail

# Everything below sits in one { ... } group so bash reads the whole script
# before running any of it. Piped in (curl | bash), the script IS stdin: a
# command that reads stdin (apt, a build step) would otherwise swallow the
# rest of it and the install would stop early without an error.
{

# The PATH of the shell that started the installer. The build below adds
# ~/.local/bin to its own PATH; whether the commands are found afterwards is
# decided against this one.
START_PATH="$PATH"

HOME_DIR="${ANCHORBOLT_HOME:-$HOME/.local/share/anchorbolt}"
AB_REPO="${ANCHORBOLT_REPO:-https://github.com/tettou771/anchorbolt}"
AB_REF="${ANCHORBOLT_REF:-main}"
TC_REPO="${TRUSSC_REPO:-https://github.com/TrussC-org/TrussC}"
TC_REF="${TRUSSC_REF:-main}"
BIN_DIR="$HOME/.local/bin"
YES="${ANCHORBOLT_YES:-0}"

for arg in "$@"; do
    case "$arg" in
        -y|--yes) YES=1 ;;
        -h|--help) sed -n '2,22p' "$0" 2>/dev/null | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "install.sh: unknown option '$arg'" >&2; exit 1 ;;
    esac
done

say()  { printf '\n==> %s\n' "$*"; }
fail() { printf 'install.sh: %s\n' "$*" >&2; exit 1; }

# The script itself usually arrives on stdin (curl | bash), so questions are
# asked on the terminal directly.
confirm() {
    [ "$YES" = "1" ] && return 0
    [ -r /dev/tty ] || fail "$1 — no terminal to ask on; run again with -y"
    printf '%s [Y/n] ' "$1" > /dev/tty
    local answer
    read -r answer < /dev/tty || answer="n"
    case "$answer" in ""|y|Y|yes|Yes) return 0 ;; *) return 1 ;; esac
}

[ "$(uname -s)" = "Linux" ] || fail "this installer covers Linux only for now"
command -v apt-get >/dev/null 2>&1 || fail "this installer needs apt (Debian/Ubuntu) for now"

# --- 1. base tools ------------------------------------------------------------
missing=()
command -v git  >/dev/null 2>&1 || missing+=(git)
command -v curl >/dev/null 2>&1 || missing+=(curl)
command -v g++  >/dev/null 2>&1 || missing+=(build-essential)
command -v make >/dev/null 2>&1 || { [[ " ${missing[*]-} " == *" build-essential "* ]] || missing+=(build-essential); }
command -v ssh-keygen >/dev/null 2>&1 || missing+=(openssh-client)

if [ "${#missing[@]}" -gt 0 ]; then
    say "Missing: ${missing[*]}"
    confirm "Install them with sudo apt-get?" || fail "cannot continue without: ${missing[*]}"
    sudo apt-get update
    sudo apt-get install -y "${missing[@]}"
fi

mkdir -p "$HOME_DIR" "$BIN_DIR"

# --- 2. TrussC + trusscli -------------------------------------------------------
# An existing trusscli is used only if it is new enough for the build flags
# anchorbolt uses (deploy and remote update run "trusscli build --release --yes").
if command -v trusscli >/dev/null 2>&1 && ! trusscli build --help 2>/dev/null | grep -q -- '--yes'; then
    fail "the trusscli on PATH ($(command -v trusscli)) is too old; run 'trusscli upgrade' and start again"
fi

if command -v trusscli >/dev/null 2>&1; then
    say "trusscli found: $(command -v trusscli)"
else
    TC_DIR="$HOME_DIR/TrussC"
    if [ -d "$TC_DIR/.git" ]; then
        say "Updating TrussC in $TC_DIR"
        git -C "$TC_DIR" fetch --depth 1 origin "$TC_REF"
        git -C "$TC_DIR" checkout -q FETCH_HEAD
    else
        say "Cloning TrussC ($TC_REF) into $TC_DIR"
        git clone --depth 1 --branch "$TC_REF" "$TC_REPO" "$TC_DIR"
    fi

    say "TrussC needs development packages (X11, OpenGL, audio, video, fonts, cmake)"
    if confirm "Install them with sudo apt-get?"; then
        "$TC_DIR/tools/install_dependencies_linux.sh" -y
    else
        echo "Skipping; the build below stops if something is missing."
    fi

    say "Building trusscli (this takes a few minutes the first time)"
    "$TC_DIR/tools/build_linux.sh" --no-deps --non-interactive --no-launch

    [ -x "$TC_DIR/tools/trusscli/bin/trusscli" ] || fail "trusscli was not built"
    ln -sf "$TC_DIR/tools/trusscli/bin/trusscli" "$BIN_DIR/trusscli"
    export PATH="$BIN_DIR:$PATH"
fi

# --- 3. anchorbolt ------------------------------------------------------------
AB_DIR="$HOME_DIR/anchorbolt"
if [ -d "$AB_DIR/.git" ]; then
    say "Updating anchorbolt in $AB_DIR"
    git -C "$AB_DIR" fetch --depth 1 origin "$AB_REF"
    git -C "$AB_DIR" checkout -q FETCH_HEAD
else
    say "Cloning anchorbolt ($AB_REF) into $AB_DIR"
    git clone --depth 1 --branch "$AB_REF" "$AB_REPO" "$AB_DIR"
fi

# The venue project only (venue/); the fleet server (server/) is a separate
# project and is not built here.
say "Building anchorbolt"
trusscli update -p "$AB_DIR/venue"
trusscli build --release --yes -p "$AB_DIR/venue"   # same flags as remote update

AB_EXE="$AB_DIR/venue/bin/anchorbolt"
[ -x "$AB_EXE" ] || fail "anchorbolt was not built (expected $AB_EXE)"
ln -sf "$AB_EXE" "$BIN_DIR/anchorbolt"

# --- 4. done ------------------------------------------------------------------
say "Installed: $("$BIN_DIR/anchorbolt" --version)"
# Decided against the PATH this script was started with (see START_PATH).
PATH_LINE='export PATH="$HOME/.local/bin:$PATH"'
need_path=0
case ":$START_PATH:" in
    *":$BIN_DIR:"*)
        # On PATH, but an anchorbolt earlier on it would run instead.
        found="$(PATH="$START_PATH" command -v anchorbolt 2>/dev/null || true)"
        if [ -n "$found" ] && [ "$found" != "$BIN_DIR/anchorbolt" ]; then
            echo
            echo "Note: 'anchorbolt' in this shell runs $found,"
            echo "which comes earlier on PATH than $BIN_DIR/anchorbolt."
            need_path=1
        fi
        ;;
    *)
        echo
        echo "$BIN_DIR is not on the PATH of the shell that ran this installer, so"
        echo "'anchorbolt' is not found there by name yet ('deploy' and remote updates"
        echo "also run 'trusscli' by name, which may be linked there too)."
        if [ -f "$HOME/.profile" ] && grep -q '\.local/bin' "$HOME/.profile" 2>/dev/null; then
            echo "Logging out and back in adds it: ~/.profile puts ~/.local/bin on PATH at"
            echo "login when the directory exists, which it does now. A new terminal window"
            echo "alone is not a new login."
        else
            echo "To add it for new shells:"
            echo "  echo '$PATH_LINE' >> ~/.bashrc"
        fi
        need_path=1
        ;;
esac
if [ "$need_path" = "1" ]; then
    NEXT="  $PATH_LINE   (this shell)
"
else
    NEXT=""
fi
cat <<EOF

Next:
${NEXT}  anchorbolt deploy <repo-url>            clone + build your app here
  cd <app> && anchorbolt start --server <url> --pair <code>

Sources are in $HOME_DIR. 'anchorbolt where' lists what anchorbolt keeps on this machine.
EOF

exit 0
}
