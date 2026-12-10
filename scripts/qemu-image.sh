#!/bin/bash
# Build and boot a QNX 8.0 x86_64 QEMU image for Backstop (Linux/WSL host).
#
#   source ~/qnxsdp/qnxsdp-env.sh
#   scripts/qemu-image.sh            # build if needed, boot in the background
#   scripts/qemu-image.sh --clean    # rebuild from scratch, then boot
#   scripts/qemu-image.sh --stop     # shut the VM down
#
#   scripts/qemu-image.sh --secure   # build the policy and enforce it
#   scripts/qemu-image.sh --open     # record what processes use (secpolgenerate)
#
# With --secure, anything the policy does not allow is denied: the AI can only
# answer the guard (docs/security.md). --open loads the same policy but denies
# nothing; /dev/secpolgenerate/policy then lists any rules still missing.
#
# Networking uses QEMU user mode, so no root, bridge or tap setup is needed:
#   host localhost:2222 -> VM ssh (22)
#   host localhost:8080 -> VM dashboard (8080)
# Then: scripts/deploy.sh   (copies the QNX build in and starts it)
#
# The VM lives in $BACKSTOP_VM (default ~/backstop-vm); its serial console is
# logged to $BACKSTOP_VM/output/console.log. A dedicated ssh key for root
# login is created at ~/.ssh/backstop_vm on first run.
#
# SPDX-License-Identifier: Apache-2.0
set -eu

if [ -z "${QNX_HOST:-}" ]; then
    echo "QNX_HOST is not set: source ~/qnxsdp/qnxsdp-env.sh first" >&2
    exit 1
fi
command -v mkqnximage >/dev/null || { echo "mkqnximage not found in PATH" >&2; exit 1; }
command -v qemu-system-x86_64 >/dev/null || { echo "qemu-system-x86_64 not installed" >&2; exit 1; }

VM=${BACKSTOP_VM:-$HOME/backstop-vm}
KEY=$HOME/.ssh/backstop_vm
SSH_PORT=${BACKSTOP_SSH_PORT:-2222}
WEB_PORT=${BACKSTOP_WEB_PORT:-8080}
SECPOL=${BACKSTOP_SECPOL:-no}
POLICY=${BACKSTOP_POLICY:-none}
HERE=$(cd "$(dirname "$0")/.." && pwd)
case "${1:-}" in
    --secure|--open)
        SECPOL=${1#--}
        make -s -C "$HERE" policy || exit 1
        POLICY=$HERE/build/policy/full.secpol
        shift ;;
esac
[ "$POLICY" != none ] && POLICY=$(readlink -f "$POLICY")
mkdir -p "$VM"
cd "$VM"

stop_vm() {
    if [ -f output/qemu.pid ] && kill -0 "$(cat output/qemu.pid)" 2>/dev/null; then
        kill "$(cat output/qemu.pid)"
        echo "VM stopped"
    fi
    rm -f output/qemu.pid
}

if [ "${1:-}" = "--stop" ]; then stop_vm; exit 0; fi

if [ ! -f "$KEY" ]; then
    mkdir -p "$HOME/.ssh" && chmod 700 "$HOME/.ssh"
    ssh-keygen -q -t ed25519 -N '' -C backstop-vm -f "$KEY"
fi

CLEAN=""
[ "${1:-}" = "--clean" ] && CLEAN="--clean"

# 4 CPUs so the 1 kHz guard, the AI process and the plant each get a core.
# mkqnximage only rebuilds when an option changed (or with --clean).
mkqnximage --type=qemu --arch=x86_64 --hostname=backstop --ssh-ident="$KEY.pub" \
    --cpu=4 --ram=1G --secpol="$SECPOL" --policy="$POLICY" --noprompt $CLEAN

stop_vm

ACCEL="-cpu max"
[ -w /dev/kvm ] && ACCEL="-enable-kvm -cpu host"
MAC=$(sed -n "s/^OPT_MACADDR='\(.*\)'/\1/p" output/options)

# Same machine as mkqnximage's runimage, but with user-mode networking.
# shellcheck disable=SC2086
qemu-system-x86_64 -smp 4 $ACCEL -m 1G \
    -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
    -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:$SSH_PORT-:22,hostfwd=tcp::$WEB_PORT-:8080" \
    -device "virtio-net-pci,netdev=net0,mac=$MAC" \
    -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
    -kernel output/ifs.bin -display none -serial file:output/console.log -monitor none \
    -pidfile output/qemu.pid -daemonize

echo "VM booting (console: $VM/output/console.log)"
printf "waiting for ssh"
for _ in $(seq 1 60); do
    if ssh -i "$KEY" -p "$SSH_PORT" -o BatchMode=yes -o ConnectTimeout=2 \
           -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR \
           root@127.0.0.1 true 2>/dev/null; then
        echo " up"
        echo "  shell:     ssh -i $KEY -p $SSH_PORT root@127.0.0.1"
        echo "  deploy:    scripts/deploy.sh"
        echo "  dashboard: http://localhost:$WEB_PORT/  (after deploy)"
        exit 0
    fi
    printf "."
    sleep 2
done
echo " timed out; see $VM/output/console.log" >&2
exit 1
