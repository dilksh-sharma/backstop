#!/bin/sh
# Copy a QNX build of Backstop to a running target and start it.
#
#   source ~/qnxsdp/qnxsdp-env.sh       # for slm, copied from the SDP
#   make qnx
#   scripts/deploy.sh                    # the local QEMU VM from qemu-image.sh
#   scripts/deploy.sh <host> [port]      # any QNX target reachable over ssh
#
# Installs into $BACKSTOP_ROOT on the target (default /data/backstop, which is
# writable on the default QNX 8.0 image), then runs backstop-start.sh.
#
# SPDX-License-Identifier: Apache-2.0
set -eu

HOST=${1:-127.0.0.1}
PORT=${2:-${BACKSTOP_SSH_PORT:-2222}}
ARCH=${ARCH:-x86_64}
ROOT=${BACKSTOP_ROOT:-/data/backstop}
KEY=${BACKSTOP_SSH_KEY:-$HOME/.ssh/backstop_vm}
HERE=$(cd "$(dirname "$0")/.." && pwd)
BIN=$HERE/build/qnx-$ARCH

SSH="ssh -p $PORT -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR"
[ -f "$KEY" ] && SSH="$SSH -i $KEY"

for b in backstopd doer plantd bs_web bs_attack bs_load; do
    [ -x "$BIN/$b" ] || { echo "missing $BIN/$b: run 'make qnx' first" >&2; exit 1; }
done

STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/backstop/bin"
cp "$BIN/backstopd" "$BIN/doer" "$BIN/plantd" "$BIN/bs_web" "$BIN/bs_attack" "$BIN/bs_load" "$STAGE/backstop/bin/"
# The System Launch and Monitor from the SDP, if the image does not have it.
if [ -n "${QNX_TARGET:-}" ] && [ -x "$QNX_TARGET/$ARCH/usr/sbin/slm" ]; then
    cp "$QNX_TARGET/$ARCH/usr/sbin/slm" "$STAGE/backstop/bin/"
fi
cp -r "$HERE/models" "$HERE/www" "$HERE/scripts" "$STAGE/backstop/"
# Public key only: the secret release key never leaves the build machine.
mkdir -p "$STAGE/backstop/keys"
[ -f "$HERE/keys/release.pub" ] && cp "$HERE/keys/release.pub" "$STAGE/backstop/keys/"

echo "Copying to root@$HOST:$ROOT"
tar -C "$STAGE" -cf - backstop | $SSH "root@$HOST" \
    "[ -f /tmp/backstop/slm.pid ] && kill \$(cat /tmp/backstop/slm.pid) 2>/dev/null && sleep 1; slay -f bs_web backstopd doer plantd 2>/dev/null; rm -rf $ROOT && mkdir -p $ROOT && cd $ROOT && tar -xf - && mv backstop/* . && rmdir backstop && chmod +x bin/* scripts/*.sh"

echo "Starting"
$SSH "root@$HOST" "BACKSTOP_ROOT=$ROOT sh $ROOT/scripts/backstop-start.sh"
