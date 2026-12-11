#!/bin/sh
# Start Backstop on the QNX target.
#   backstop-start.sh [model]
# Install root: $BACKSTOP_ROOT, default /data/backstop (falls back to /opt/backstop).
# Extra backstopd options: $BACKSTOP_OPTS.
# If a security policy is in use, each service starts with its own type
# (see policy/backstop.secpol); the guard gives the AI its type itself.
# SPDX-License-Identifier: Apache-2.0

ROOT=${BACKSTOP_ROOT:-/data/backstop}
[ -d "$ROOT" ] || ROOT=/opt/backstop
MODEL=${1:-$ROOT/models/v1.bsnn}
# With a release public key installed, only signed models are accepted.
KEY_OPT=
[ -f "$ROOT/keys/release.pub" ] && KEY_OPT="-K $ROOT/keys/release.pub"
LOG=${BACKSTOP_LOG:-/tmp/backstop}

T_PLANT="" T_GUARD="" T_WEB=""
if [ -e /proc/boot/secpol.bin ] || [ -e /data/var/secpol/secpol.bin ]; then
    T_PLANT="on -T plantd_t" T_GUARD="on -T backstopd_t" T_WEB="on -T bs_web_t"
fi

mkdir -p "$LOG"
# stop a previous run, its guard respawn loop first
[ -f "$LOG/respawn.pid" ] && kill "$(cat "$LOG/respawn.pid")" 2>/dev/null
slay -f bs_web backstopd doer plantd 2>/dev/null
: > "$LOG/backstopd.log"

$T_PLANT $ROOT/bin/plantd < /dev/null > "$LOG/plantd.log" 2>&1 &
sleep 1
# The guard is restarted if it ever exits. While it is down, plantd's driver
# holds the robot with its own stabiliser (see src/plant/plantd.c).
(
    while :; do
        $T_GUARD $ROOT/bin/backstopd -v $KEY_OPT ${BACKSTOP_OPTS:-} -m "$MODEL" -D $ROOT/bin/doer >> "$LOG/backstopd.log" 2>&1
        echo "backstop-start: backstopd exited ($?) at $(date), restarting" >> "$LOG/backstopd.log"
        sleep 1
    done
) < /dev/null > /dev/null 2>&1 &
echo $! > "$LOG/respawn.pid"
sleep 1
$T_WEB $ROOT/bin/bs_web $KEY_OPT -p 8080 -w $ROOT/www -M $ROOT/models < /dev/null > "$LOG/bs_web.log" 2>&1 &
sleep 1

if [ -e /dev/backstop/stats ]; then
    echo "Backstop running${T_GUARD:+ under the security policy}. Logs in $LOG."
else
    echo "backstopd did not come up; see $LOG/backstopd.log" >&2
    cat "$LOG/backstopd.log" >&2
    exit 1
fi
echo "  dashboard        http://<this-ip>:8080/"
echo "  cat /dev/backstop/stats"
echo "  cat /dev/backstop/events"
echo "  echo 'fault crash' > /dev/backstop/ctl"
echo "  echo 'load $ROOT/models/v2.bsnn' > /dev/backstop/ctl"
