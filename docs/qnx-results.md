# Results on QNX 8.0

Everything below was measured on **QNX 8.0.0** (`uname -a`:
`QNX backstop 8.0.0 2026/10/30 x86pc x86_64`). It ran as an x86_64 QEMU
image built with `mkqnximage` from SDP 8.0, with 4 vCPUs and 1 GB RAM, using
KVM inside WSL2 on Windows 11. That makes it **nested virtualization**: QNX
runs in a VM that runs in another VM. The logic results carry over to real
hardware. The worst-case timing figures do not; they are dominated by the
host pausing virtual CPUs (see below).

Reproduce:

```sh
source ~/qnxsdp/qnxsdp-env.sh
make qnx && scripts/qemu-image.sh --secure && scripts/deploy.sh
ssh -i ~/.ssh/backstop_vm -p 2222 root@127.0.0.1
cat /dev/backstop/stats
```

## Processes and priorities

```
$ pidin -f anbp
     pid name                              tid prio
  765974 data/backstop/bin/plantd            1  60r   robot simulator
  778263 data/backstop/bin/backstopd         1  60f   guard: 1 kHz RT thread
  778263 data/backstop/bin/backstopd         2  10f   guard: management (stats, ctl)
  778263 data/backstop/bin/backstopd         3  10f   guard: supervisor (spawns doer)
  786457 data/backstop/bin/doer              1  40f   the AI (untrusted)
  790552 data/backstop/bin/bs_web            1  10r   dashboard
```

The guard's RT channel has `_NTO_CHF_FIXED_PRIORITY`, so the AI's messages
can't change the guard's priority.

## Every fault, on the target

One run of `echo <cmd> > /dev/backstop/ctl` per fault. The robot stayed
upright throughout (final tilt 0.03 rad).

| Fault | First guard reaction | Outcome |
|---|---|---|
| `fault crash` | `DEADLINE` on the next cycle (1 ms) | process gone 33 ms later (SIGABRT), restarted after 20 ms more |
| `fault hang` | `DEADLINE` on the next cycle | killed after exactly 100 missed cycles, restarted 22 ms later |
| `slay -s KILL doer` while it is blocked on the guard | `DEAD` in the same cycle | restarted 21 ms later; AI trusted again after 200 cycles |
| `fault nan 50` | `RANGE` in the same cycle | none of the 50 NaN commands reached the motor |
| `fault slow 60` | `DEADLINE` | covered by the safe controller |
| `push 3` | `ENVELOPE` in the same cycle | robot recovered |
| `load v3_nogyro.bsnn` | probation | rolled back after 1.15 s (`ENVELOPE`, 30% probation limit) |
| `load corrupt.bsnn` | refused at load | `crc mismatch`; nothing changed |
| `load tampered.bsnn` (guard started with `-K keys/release.pub`) | refused at load | `bad signature`: CRC valid, signature not; nothing changed |
| `load v4_heavy.bsnn` | probation | rolled back on its first answer (`DEADLINE`) |
| `load v2.bsnn` | probation | promoted after exactly 10,000 clean cycles |

A crash is usually caught *before* the kernel has finished removing the
process. The AI stops answering, the 400 µs deadline fires, and the safe
controller is driving. The connection-closed (`DEAD`) path then confirms it.
A process killed outright is caught by `DEAD` in the same cycle.

## Timing (60 s, no faults)

| Measure | Result |
|---|---|
| Cycles | 60,139 |
| AI in control | 98.8% |
| AI answer time (state reply → action received) | mean 6.7 µs · p99 ≤ 40 µs · max 243 µs |
| Deadline misses at 400 µs | 3 (0.005%) |
| Cycle period | median 1000 µs · 88% within ±100 µs · max 11.6 ms |
| Catch-up timer ticks merged | 108 |

**What the long cycles are.** QNX here runs on virtual CPUs that the
Windows host can pause for several milliseconds at a time. When the guard's
vCPU is paused, the cycle stretches. When the AI's vCPU is paused, the AI
misses its deadline and the safe controller drives for that cycle, which is
the guard doing its job. Raising the deadline from 400 µs to 900 µs did not
reduce the misses, which confirms they come from the pauses, not from the
AI's compute time. On real hardware these figures should be much tighter.
We haven't measured that yet.

**Things QEMU taught us, now in the code:**

- After a late timer expiry, the kernel delivers the missed periods back to
  back (we saw ticks 9 µs apart). Starting a cycle that quickly would judge
  the AI before it could possibly answer. The guard now merges any tick that
  arrives within half a period of the last one (`ticks_coalesced` in
  `/dev/backstop/stats`).
- The first probation rules were too fragile for a system that has
  occasional hiccups. A single system-caused miss rolled back a good model,
  and a 3 s probation once promoted the broken v3. See *How probation is
  tuned* in [fault-campaign-host.md](fault-campaign-host.md).
- QNX 8 rejects `ClockPeriod()` changes ("Not supported") and has no
  `TIMER_PRECISE`. Its timers are already high resolution, so backstopd's
  `-c` option isn't needed on QNX 8.

## Security policy

The same results hold on the image with the security policy enforced. A
process with the AI's type is denied every attempt to go around the guard
(0 of 5); see [security.md](security.md).

## Dashboard

`bs_web` runs on the target and reads the same `/dev/backstop/*` files as
`cat`. QEMU forwards the VM's port 8080 to the host, so the dashboard opens
at `http://localhost:8080/`, and the header reads **QNX 8.0**. The guided
demo (`/?demo`) ran end to end against the target.

## Who guards the guard

The guard was killed and frozen on the target while the robot balanced
(QNX 8.0, security policy enforced, services run by `slm`):

```
# slay -s KILL backstopd        (three times, 3 s apart)
plantd: tick 13261: commanding guard disconnected
plantd: tick 13267: no command for 6 ms, driver fallback on
plantd: tick 13271: guard back after 10 ms, driver fallback off
slm: Component 'backstopd' (pid 868377) terminated by uncaught signal 9
backstopd: guard restarted: driver held robot 10 ms
...
backstopd: guard restarted: driver held robot 11 ms
backstopd: guard restarted: driver held robot 9 ms

# slay -s STOP backstopd; sleep 2; slay -s CONT backstopd
plantd: tick 22155: no command for 6 ms, driver fallback on
plantd: tick 24170: guard back after 2021 ms, driver fallback off
backstopd: guard stalled: driver held robot 2021 ms
```

slm restarts a component the moment it exits, so a killed guard is back in
about 10 ms; the shell respawn loop this replaced took 1,025 ms (it slept
1 s first). A frozen guard has not exited, so slm does nothing and the
driver covers the whole stall. Killing `plantd` makes slm restart it and
then the guard, which depends on it; killing `bs_web` restarts only
`bs_web`. Under the enforced policy, `on -T doer_t bs_attack` still gets 0
of 5 attempts.

The robot stayed upright in every run: the largest tilt the guard recorded
in the seconds after a kill or a freeze was 0.078 rad (a fall is 1.2 rad),
and the AI was back in control within a second of the guard's return. The same
mechanism caught a 6 ms vCPU stall of the guard at start-up. Silence is
detected after 5 ms (`BS_PLANT_SILENCE_MS`); "no command for 11 ms" is the
first timer wake-up after the kill under QEMU, and the plant applies every
millisecond that really passed. Simulation of the same, 100 trials per row:
`make guard` (see the README).
