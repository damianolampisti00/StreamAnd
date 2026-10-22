# SPDX-License-Identifier: GPL-3.0-or-later
# Sourced by the client's build scripts: finds the BlackBerry 10 Native SDK.
#
#   BBNDK       the SDK's root (default: C:\bbndk on Windows, ~/bbndk elsewhere)
#   QNX_HOST    override the host tools directory
#   QNX_TARGET  override the target directory
# HOST_OS before PATH changes: the SDK's tools include a uname of their own
case "$(uname -s)" in
MINGW* | MSYS* | CYGWIN*) HOST_OS=windows BBNDK=${BBNDK:-/c/bbndk} HOSTDIR=win32/x86 ;;
*) HOST_OS=linux BBNDK=${BBNDK:-$HOME/bbndk} HOSTDIR=linux/x86 ;;
esac
# the system ssh too: the SDK ships an old one
SYS_SSH=$(command -v ssh)
export QNX_HOST=${QNX_HOST:-$BBNDK/ndk/host_10_3_1_12/$HOSTDIR}
export QNX_TARGET=${QNX_TARGET:-$BBNDK/ndk/target_10_3_1_995/qnx6}
export PATH=$QNX_HOST/usr/bin:$PATH
if ! command -v qcc >/dev/null; then
    echo "qcc not found: install the BlackBerry 10 Native SDK 10.3.1 and set BBNDK" >&2
    exit 1
fi
