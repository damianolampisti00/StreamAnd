#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build client/out/h264probe and generate 720x720 H.264 Annex-B test streams.
# Usage: bash client/tools/build-h264probe.sh [--run]
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
CLIENT=$(cd "$HERE/.." && pwd)
REPO=$(cd "$CLIENT/.." && pwd)
OUT=$CLIENT/out
PROBE_DIR=$OUT/probe
mkdir -p "$PROBE_DIR"

"$HERE/fetch-omxil.sh"

if [ -f "$CLIENT/env.sh" ] && ( . "$CLIENT/env.sh" >/dev/null 2>&1 ); then
    . "$CLIENT/env.sh"
    echo "Building h264probe with qcc..."
    qcc -Vgcc_ntoarmv7le -O2 -Wall -Wextra -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=softfp \
        -I"$CLIENT/third_party/omxil" "$HERE/h264probe.c" -o "$OUT/h264probe"
else
    echo "Building h264probe with bb10-clang in docker..."
    docker run --rm -v "$CLIENT:/src" --entrypoint sh bb10-cxx20:19.1.7-6-build -c \
        '/opt/bb10-cxx20/bin/bb10-clang -O2 -Wall -Wextra -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=softfp -I/src/third_party/omxil /src/tools/h264probe.c -o /src/out/h264probe'
fi

PY=python3
if [ -x "$REPO/server/.venv/bin/python" ]; then
    PY="$REPO/server/.venv/bin/python"
fi
"$PY" "$HERE/make-h264-probe-streams.py" "$PROBE_DIR"

if [ "${1:-}" != "--run" ]; then
    echo ""
    echo "Built: $OUT/h264probe"
    echo "Run on BB10:"
    echo "  PHONE_IP=<ip> SSH_KEY=<key> bash client/tools/build-h264probe.sh --run"
    exit 0
fi

if [ -n "${SSH_HOST:-}" ]; then
    SSH=("${SYS_SSH:-ssh}" "$SSH_HOST")
else
    : "${PHONE_IP:?set PHONE_IP (or SSH_HOST)}" "${SSH_KEY:?set SSH_KEY (or SSH_HOST)}"
    SSH=("${SYS_SSH:-ssh}" -i "$SSH_KEY" -o HostKeyAlgorithms=ssh-rsa -o PubkeyAcceptedAlgorithms=ssh-rsa
         -o KexAlgorithms=diffie-hellman-group14-sha1 -o Ciphers=aes128-cbc -o MACs=hmac-sha1
         -o ConnectTimeout=10 ${SSH_OPTS:-} "root@$PHONE_IP")
fi
REMOTE=/tmp/streamand-probe
trap '"${SSH[@]}" "rm -rf $REMOTE" >/dev/null 2>&1 || true' EXIT
"${SSH[@]}" "mkdir -p $REMOTE"
for f in "$OUT/h264probe" "$PROBE_DIR/probe_720_baseline.h264" "$PROBE_DIR/probe_720_high.h264" "$PROBE_DIR/probe_720_reconfig.h264"; do
    "${SSH[@]}" "cat > $REMOTE/$(basename "$f")" < "$f"
done
"${SSH[@]}" "chmod +x $REMOTE/h264probe && \
  echo '=== 1) 720x720 baseline realtime ===' && $REMOTE/h264probe -w 720 -h 720 -f 30 $REMOTE/probe_720_baseline.h264 && \
  echo '=== 2) 720x720 baseline asfast ==='   && $REMOTE/h264probe -w 720 -h 720 -f 30 -a $REMOTE/probe_720_baseline.h264 && \
  echo '=== 3) 720x720 high CABAC ==='       && $REMOTE/h264probe -w 720 -h 720 -f 30 $REMOTE/probe_720_high.h264 && \
  echo '=== 4) 720x720 -> 720x718 -> 720x720 reconfig ===' && $REMOTE/h264probe -w 720 -h 720 -f 30 $REMOTE/probe_720_reconfig.h264"
