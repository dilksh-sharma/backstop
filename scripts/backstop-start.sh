#!/bin/sh
# Start Backstop on the QNX target, under the System Launch and Monitor (slm).
#   backstop-start.sh [model]
# Install root: $BACKSTOP_ROOT, default /data/backstop (falls back to /opt/backstop).
# Extra backstopd options: $BACKSTOP_OPTS.
#
# slm starts the three services in order, waiting for each to come up:
#   plantd     the robot (or its driver)      waits for /dev/name/local/backstop_plant
#   backstopd  the guard; it starts the AI     waits for /dev/backstop/stats
#   bs_web     the dashboard
# and restarts any of them that dies. While the guard is down, plantd's
# driver holds the robot with its own stabiliser (src/plant/plantd.c); the
# AI is a child of the guard and is supervised by it, not by slm.
# If a security policy is in use, slm starts each service with its own type
# (policy/backstop.secpol); the guard gives the AI its type itself.
# The generated configuration is left in $LOG/backstop-slm.xml.
# SPDX-License-Identifier: Apache-2.0

ROOT=${BACKSTOP_ROOT:-/data/backstop}
[ -d "$ROOT" ] || ROOT=/opt/backstop
MODEL=${1:-$ROOT/models/v1.bsnn}
# With a release public key installed, only signed models are accepted.
KEY_OPT=
[ -f "$ROOT/keys/release.pub" ] && KEY_OPT="-K $ROOT/keys/release.pub"
LOG=${BACKSTOP_LOG:-/tmp/backstop}
SLM=$ROOT/bin/slm
[ -x "$SLM" ] || SLM=slm

POLICY= T_SLM=
if [ -e /proc/boot/secpol.bin ] || [ -e /data/var/secpol/secpol.bin ]; then POLICY=1 T_SLM="on -T slm_t"; fi
type_of() { [ -n "$POLICY" ] && echo "    <SLM:type>$1</SLM:type>"; }

mkdir -p "$LOG"
# Stop a previous run: slm first (it stops what it started), then anything left.
[ -f "$LOG/slm.pid" ] && kill "$(cat "$LOG/slm.pid")" 2>/dev/null && sleep 1
slay -f bs_web backstopd doer plantd 2>/dev/null
: > "$LOG/backstopd.log"

XML=$LOG/backstop-slm.xml
cat > "$XML" <<EOF
<SLM:system>
  <SLM:component name="plantd">
    <SLM:command>$ROOT/bin/plantd</SLM:command>
$(type_of plantd_t)
    <SLM:stdin>/dev/null</SLM:stdin>
    <SLM:stdout iomode="a">$LOG/plantd.log</SLM:stdout>
    <SLM:stderr iomode="a">$LOG/plantd.log</SLM:stderr>
    <SLM:repair>restart</SLM:repair>
    <SLM:waitfor wait="pathname" polltime="20:5000">/dev/name/local/backstop_plant</SLM:waitfor>
  </SLM:component>

  <SLM:component name="backstopd">
    <SLM:depend>plantd</SLM:depend>
    <SLM:command>$ROOT/bin/backstopd</SLM:command>
    <SLM:args>-v $KEY_OPT ${BACKSTOP_OPTS:-} -m $MODEL -D $ROOT/bin/doer</SLM:args>
$(type_of backstopd_t)
    <SLM:stdin>/dev/null</SLM:stdin>
    <SLM:stdout iomode="a">$LOG/backstopd.log</SLM:stdout>
    <SLM:stderr iomode="a">$LOG/backstopd.log</SLM:stderr>
    <SLM:stop timeout="2000">SIGTERM</SLM:stop>
    <SLM:repair>restart</SLM:repair>
    <SLM:waitfor wait="pathname" polltime="20:5000">/dev/backstop/stats</SLM:waitfor>
  </SLM:component>

  <SLM:component name="bs_web">
    <SLM:depend state="stateless">backstopd</SLM:depend>
    <SLM:command>$ROOT/bin/bs_web</SLM:command>
    <SLM:args>$KEY_OPT -p 8080 -w $ROOT/www -M $ROOT/models</SLM:args>
$(type_of bs_web_t)
    <SLM:stdin>/dev/null</SLM:stdin>
    <SLM:stdout iomode="a">$LOG/bs_web.log</SLM:stdout>
    <SLM:stderr iomode="a">$LOG/bs_web.log</SLM:stderr>
    <SLM:repair>restart</SLM:repair>
  </SLM:component>

  <SLM:module name="backstop">
    <SLM:member>plantd</SLM:member>
    <SLM:member>backstopd</SLM:member>
    <SLM:member>bs_web</SLM:member>
  </SLM:module>
</SLM:system>
EOF

# -R: up to 30 restarts a minute per component (slm's default is 2).
$T_SLM $SLM -V -R 30/min "$XML" < /dev/null > "$LOG/slm.log" 2>&1 &
echo $! > "$LOG/slm.pid"

i=0
while [ ! -e /dev/backstop/stats ] && [ $i -lt 15 ]; do sleep 1; i=$((i + 1)); done
if [ -e /dev/backstop/stats ]; then
    sleep 1    # let bs_web bind its port
    echo "Backstop running under slm${POLICY:+ and the security policy}. Logs in $LOG."
else
    echo "backstopd did not come up; see $LOG/slm.log and $LOG/backstopd.log" >&2
    cat "$LOG/slm.log" "$LOG/backstopd.log" >&2
    exit 1
fi
echo "  dashboard        http://<this-ip>:8080/"
echo "  cat /dev/backstop/stats"
echo "  cat /dev/backstop/events"
echo "  echo 'fault crash' > /dev/backstop/ctl"
echo "  echo 'load $ROOT/models/v2.bsnn' > /dev/backstop/ctl"
