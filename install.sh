#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Installs the StreamAnd server for the current user (no root needed):
# a Python virtual environment, the pinned Android-side programs, the
# settings, and systemd user services that start at boot.
#
#   sh install.sh [--port N] [--lang it] [--bridge] [--no-start]
#   sh install.sh --uninstall [--purge]
#
#   --port N     the hub's TLS port (default 3970)
#   --lang L     language of the messages on the phone (en, it)
#   --bridge     also run the WebSocket bridge (for use away from home)
#   --no-start   install only
#   --uninstall  stop and remove the services and the program; --purge also
#                removes the data (keys, certificate) and the settings
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
DATA=${XDG_DATA_HOME:-$HOME/.local/share}/streamand
CONF=${XDG_CONFIG_HOME:-$HOME/.config}/streamand
UNITS=${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user
VENV=$DATA/venv
PORT= LANG_= BRIDGE=0 START=1 UNINSTALL=0 PURGE=0

while [ $# -gt 0 ]; do
    case $1 in
    --port) PORT=$2; shift ;;
    --lang) LANG_=$2; shift ;;
    --bridge) BRIDGE=1 ;;
    --no-start) START=0 ;;
    --uninstall) UNINSTALL=1 ;;
    --purge) PURGE=1 ;;
    *) echo "unknown option $1 (see the top of install.sh)"; exit 2 ;;
    esac
    shift
done

say() { printf '\n== %s\n' "$*"; }
distro() { . /etc/os-release 2>/dev/null; echo "${ID:-unknown} ${ID_LIKE:-}"; }
hint_pkg() { # what to install, by distribution
    case $(distro) in
    *arch*) echo "sudo pacman -S $1" ;;
    *debian* | *ubuntu* | *raspbian*) echo "sudo apt install $2" ;;
    *fedora*) echo "sudo dnf install $3" ;;
    *) echo "install $2 with your package manager" ;;
    esac
}

if [ $UNINSTALL = 1 ]; then
    say "Removing StreamAnd"
    systemctl --user disable --now streamand-hub streamand-android streamand-bridge 2>/dev/null || true
    rm -f "$UNITS"/streamand-hub.service "$UNITS"/streamand-android.service "$UNITS"/streamand-bridge.service
    systemctl --user daemon-reload
    rm -rf "$VENV"
    if [ $PURGE = 1 ]; then
        rm -rf "$DATA" "$CONF"
        echo "Program, data and settings removed."
    else
        echo "Program removed; keys, certificate and settings kept in $DATA and $CONF (--purge removes them)."
    fi
    exit 0
fi

say "Checking requirements"
if ! command -v python3 >/dev/null || ! python3 -c 'import sys; sys.exit(sys.version_info < (3, 10))'; then
    echo "Python 3.10 or newer is needed: $(hint_pkg python python3 python3)"
    exit 1
fi
if ! python3 -c 'import venv, ensurepip' 2>/dev/null; then
    echo "Python's venv module is missing: $(hint_pkg python python3-venv python3)"
    exit 1
fi
if [ -z "$STREAMAND_ADB" ] && [ -f "$CONF/env" ]; then # an update: the adb chosen last time
    STREAMAND_ADB=$(sed -n 's/^STREAMAND_ADB=//p' "$CONF/env")
fi
if [ -n "$STREAMAND_ADB" ] && [ ! -x "$STREAMAND_ADB" ]; then
    echo "STREAMAND_ADB=$STREAMAND_ADB is not an executable file"
    exit 1
fi
if ! command -v adb >/dev/null && [ -z "$STREAMAND_ADB" ]; then
    echo "adb is missing: $(hint_pkg 'android-tools android-udev' 'adb' 'android-tools')"
    exit 1
fi
command -v systemctl >/dev/null || { echo "systemd is needed for the services"; exit 1; }
echo "ok: $(python3 --version), adb $(command -v adb || echo "$STREAMAND_ADB")"

say "Installing the program in $VENV"
mkdir -p "$DATA"
[ -x "$VENV/bin/python" ] || python3 -m venv "$VENV"
"$VENV/bin/pip" install --quiet --upgrade "$HERE/server"
"$VENV/bin/streamand" --version

say "Downloading the Android-side programs (checked by SHA-256)"
"$VENV/bin/streamand" fetch-deps

say "Settings in $CONF"
mkdir -p "$CONF"
if [ ! -f "$CONF/profiles.json" ]; then
    echo '{}' > "$CONF/profiles.json"
    echo "No apps yet: add them from the phone (swipe down, \"Add an app\") or with streamand apps add."
fi
[ -f "$CONF/env" ] || cp "$HERE/server/streamand.env.example" "$CONF/env"
set_env() { # key value: replace or add a line in the env file
    if grep -q "^$1=" "$CONF/env"; then
        sed -i "s|^$1=.*|$1=$2|" "$CONF/env"
    else
        echo "$1=$2" >> "$CONF/env"
    fi
}
[ -n "$STREAMAND_ADB" ] && set_env STREAMAND_ADB "$STREAMAND_ADB" # an adb outside PATH
[ -n "$PORT" ] && set_env STREAMAND_PORT "$PORT"
[ -n "$LANG_" ] && set_env STREAMAND_LANG "$LANG_"
echo "env: $(grep -E '^STREAMAND_(PORT|LANG)=' "$CONF/env" | tr '\n' ' ')"

say "Services"
mkdir -p "$UNITS"
cp "$HERE"/server/systemd/streamand-hub.service "$HERE"/server/systemd/streamand-android.service \
    "$HERE"/server/systemd/streamand-bridge.service "$UNITS/"
systemctl --user daemon-reload
SERVICES="streamand-hub streamand-android"
[ $BRIDGE = 1 ] && SERVICES="$SERVICES streamand-bridge"
if [ $START = 1 ]; then
    systemctl --user enable $SERVICES
    systemctl --user restart $SERVICES
else
    systemctl --user enable $SERVICES
fi
if loginctl show-user "$(id -un)" -p Linger 2>/dev/null | grep -q yes; then
    echo "lingering already on: the services run without a login"
elif loginctl enable-linger "$(id -un)" 2>/dev/null; then
    echo "lingering on: the services run without a login"
else
    echo "To keep the services running when you are not logged in: sudo loginctl enable-linger $(id -un)"
fi

say "Check"
sleep 3
"$VENV/bin/streamand" doctor || true

P=$(grep -E '^STREAMAND_PORT=' "$CONF/env" | cut -d= -f2)
cat <<EOF

Next:
  1. Open TCP port ${P:-3970} to your home network, e.g. with ufw:
     sudo ufw allow from <your network, like 192.168.x.0/24> to any port ${P:-3970} proto tcp
  2. Pair a phone: $VENV/bin/streamand pair
  3. On the phone, swipe down from the top and choose "Add an app"
     (or here: $VENV/bin/streamand apps, then streamand apps add <package>)
EOF
