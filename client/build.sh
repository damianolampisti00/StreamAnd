#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds the StreamAnd client and packages it as a development-mode .bar.
#
# Usage:  bash client/build.sh [--install]
#
#   --install   copy the .bar to a rooted phone over SSH and install it with
#               tools/installbar.sh. Needs PHONE_IP and SSH_KEY (the phone's
#               root key); without root, install the .bar with DBBT instead.
#               SSH_OPTS adds options of your own (e.g. a known_hosts file).
#
# Needs the BlackBerry 10 Native SDK 10.3.1 (see env.sh) and a Java runtime
# for the packager (the SDK's own JRE is used when present).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.sh"
TP=$HERE/third_party
OUT=${OUT:-$HERE/out}
INSTALL=0
[ "$1" = --install ] && INSTALL=1

DESC=$HERE/bar/bar-descriptor.xml
ver=$(sed -n 's:.*<versionNumber>\([^<]*\)</versionNumber>.*:\1:p' "$DESC")
# buildId: the number of commits, so every commit installs as an update
build=${BUILD_ID:-$(git -C "$HERE" rev-list --count HEAD 2>/dev/null || echo 0)}

STAGE=$OUT/stage
rm -rf "$STAGE" && mkdir -p "$STAGE/assets"
CFLAGS=(-Vgcc_ntoarmv7le -O2 -Wall -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=softfp
        -I"$TP/libjpeg-turbo/include" -I"$TP/mbedtls/include" -I"$TP/opus/include"
        -I"$QNX_TARGET/usr/include/freetype2")
# the app
qcc "${CFLAGS[@]}" "$HERE/src/main.c" "$HERE/src/menubar.c" "$HERE/src/net.c" "$HERE/src/files.c" -o "$STAGE/streamand" \
    "$TP/libjpeg-turbo/lib/armv7/libjpeg-turbo.a" "$TP/mbedtls/lib/armv7/libmbedtls_all.a" \
    "$TP/opus/lib/libopus.a" \
    -lbps -lscreen -lEGL -lGLESv2 -lasound -laudio_manager -lsocket -lm -lclipboard -lfreetype
# its background service (notifications)
qcc "${CFLAGS[@]}" "$HERE/src/service.c" "$HERE/src/net.c" -o "$STAGE/streamand-service" \
    "$TP/mbedtls/lib/armv7/libmbedtls_all.a" -lbps -lsocket -lm
ntoarmv7-strip "$STAGE/streamand" "$STAGE/streamand-service"
sed "s:<buildId>[0-9]*</buildId>:<buildId>$build</buildId>:" "$DESC" > "$STAGE/bar-descriptor.xml"
cp "$HERE/bar/icon.png" "$STAGE/"
cp "$HERE/bar/cover.png" "$HERE/assets/cacert.pem" "$STAGE/assets/"

BAR=$OUT/StreamAnd-$ver.$build.bar
case $HOST_OS in
windows)
    # the .bat launcher: the sh one builds a ':'-separated classpath that
    # Windows java can't read
    # the packager needs Java 7 or 8 (newer ones refuse its SecurityManager):
    # the SDK's own JRE (a glob: the SDK's tools shadow ls)
    for JRE in "$BBNDK"/features/com.qnx.tools.jre.win32.x86_64_*/jre; do
        [ -d "$JRE" ] && export JAVA_HOME=$JRE PATH=$JRE/bin:$PATH
    done
    (cd "$STAGE" && QNX_HOST=$(cygpath -w "$QNX_HOST") QNX_TARGET=$(cygpath -w "$QNX_TARGET") \
        JAVA_HOME=$(cygpath -w "$JAVA_HOME") cmd //c blackberry-nativepackager.bat \
        -package "$(cygpath -w "$BAR")" bar-descriptor.xml -configuration Device-Release -devMode)
    ;;
*)
    (cd "$STAGE" && blackberry-nativepackager -package "$BAR" bar-descriptor.xml \
        -configuration Device-Release -devMode)
    ;;
esac
echo "Created $BAR"

[ $INSTALL = 1 ] || exit 0
: "${PHONE_IP:?set PHONE_IP to the phone\'s address}" "${SSH_KEY:?set SSH_KEY to the phone\'s root key}"
# BB10's sshd only speaks these old algorithms
SSH=("${SYS_SSH:-ssh}" -i "$SSH_KEY" -o HostKeyAlgorithms=ssh-rsa -o PubkeyAcceptedAlgorithms=ssh-rsa
     -o KexAlgorithms=diffie-hellman-group14-sha1 -o Ciphers=aes128-cbc -o MACs=hmac-sha1
     -o ConnectTimeout=10 $SSH_OPTS root@$PHONE_IP)
DL=/accounts/1000/shared/downloads
name=$(basename "$BAR")
"${SSH[@]}" "cat > $DL/$name" < "$BAR"
"${SSH[@]}" "cat > $DL/installbar.sh" < "$HERE/tools/installbar.sh"
"${SSH[@]}" "cat $DL/installbar.sh | sh -s -- $name"
