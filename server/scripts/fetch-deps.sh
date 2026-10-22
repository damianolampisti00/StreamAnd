#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Downloads the two programs StreamAnd pushes to the Android device, checked
# against pinned SHA-256 sums, into the data directory's deps/:
#   scrcpy-server v4.1 (Apache-2.0, github.com/Genymobile/scrcpy)
#   sndcpy v1.1 (MIT, github.com/rom1v/sndcpy), audio capture on Android 10+
# scrcpy-server must match the version the service speaks exactly.
set -e
DEPS=${STREAMAND_DATA:-${XDG_DATA_HOME:-$HOME/.local/share}/streamand}/deps
mkdir -p "$DEPS"
cd "$DEPS"

fetch() { # url file sha256
    if [ -f "$2" ] && echo "$3  $2" | sha256sum -c - >/dev/null 2>&1; then
        echo "$2: present"
        return
    fi
    curl -fsSL -o "$2.part" "$1"
    echo "$3  $2.part" | sha256sum -c - >/dev/null || { echo "$2: checksum mismatch" >&2; rm -f "$2.part"; exit 1; }
    mv "$2.part" "$2"
    echo "$2: downloaded"
}

fetch https://github.com/Genymobile/scrcpy/releases/download/v4.1/scrcpy-server-v4.1 \
    scrcpy-server-v4.1 deacb991ed2509715160ffdc7907e47b4160eb30d1566217e9047fd5b8850cae
fetch https://github.com/rom1v/sndcpy/releases/download/v1.1/sndcpy-v1.1.zip \
    sndcpy-v1.1.zip b045320ddddbc5a237d6d95213c664f03b2f46ef8bbfcef91c2d95644ed42bbc
if ! echo "4216b69b647aeec7cbe9ab7d991f406eb27ebc7f76e0d1fadd4c291d23eff03c  sndcpy.apk" | sha256sum -c - >/dev/null 2>&1; then
    unzip -o -q -j sndcpy-v1.1.zip sndcpy.apk
    echo "4216b69b647aeec7cbe9ab7d991f406eb27ebc7f76e0d1fadd4c291d23eff03c  sndcpy.apk" | sha256sum -c - >/dev/null
    echo "sndcpy.apk: extracted"
fi
echo "dependencies in $DEPS"
