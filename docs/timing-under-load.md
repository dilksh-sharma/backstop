# Timing under CPU load (QNX 8.0)

A real robot computer is never idle. This test runs Backstop on QNX 8.0 while
other programs try to take the CPU away from it, and checks two things: does
the guard still run every millisecond, and is the robot still held when the AI
itself gets no CPU at all?

## Setup

- QNX 8.0, x86_64 under QEMU/KVM, 4 virtual CPUs, Backstop running under its
  security policy (`scripts/backstop-start.sh`), model `v1`.
- Priorities (SCHED_FIFO): guard real-time thread **60**, AI process (`doer`)
  **40**, everything else **10** (shell, dashboard, the guard's management and
  supervisor threads).
- Load: [`tools/bs_load.c`](../tools/bs_load.c) starts N threads that spin at a
  chosen priority and all stop after 20 s.
- Each scenario: `echo "stats reset" > /dev/backstop/ctl`, 20 s of load (or
  idle), then `cat /dev/backstop/stats`. The guard records the worst robot state
  since the reset (`peak` line).

## Results

| Scenario | AI in control | AI deadline misses | Guard cycle: mean / worst gap | AI answer time: mean / max | Worst tilt | Worst envelope |
|---|---|---|---|---|---|---|
| Quiet | 100% | 0 | 1.001 ms / 3.3 ms | 10.3 / 285 µs | 0.031 rad | 38% |
| 8 threads at priority 10 (CPUs oversubscribed 2x, below the AI) | **100%** | 0 | 1.001 ms / 2.1 ms | 8.1 / 328 µs | 0.032 rad | 39% |
| 3 threads at priority 50 (above the AI, one CPU left) | 98.3% | 3 | 1.001 ms / 2.0 ms | 10.1 / 362 µs | 0.031 rad | 35% |
| 8 threads at priority 50 (above the AI, all CPUs taken) | 3.8% (only before and after the load) | 19,990 (every cycle under load) | 1.001 ms / 2.3 ms | none during the load | 0.036 rad | 11% |

About 21,200 guard cycles per scenario. Deadline 400 µs. A fall is a tilt
beyond 1.2 rad; 100% envelope is the edge of the region the safe controller can
always recover from.

## What it shows

- **Load below the AI's priority does not touch it.** Eight spinning threads,
  twice as many as there are CPUs, and the AI still answered every one of
  21,194 cycles on time. This is QNX's priority scheduling doing its job: the
  AI and the guard always run before ordinary work.
- **Load above the AI starves the AI, never the guard.** With every CPU taken
  by priority-50 threads the AI got no CPU for 20 s. The guard, at 60, kept its
  1 ms cycle (mean 1.001 ms), saw every missed deadline, and drove the robot
  with the safe controller on every one of those cycles. Worst tilt 0.036 rad:
  the robot stood still in the middle of the track.
- **Recovery is automatic.** After 100 missed deadlines the guard ordered the
  hung AI killed. The starved process could only finish exiting once the load
  stopped; the guard restarted it 22 ms later and handed control back after 200
  clean answers. From the event log:

  ```
  22 tick=269308 mode AI->SAFE reason=DEADLINE
  23 tick=269407 doer kill hung late_ticks=100
  24 tick=289295 note doer exited (status 0x9)
  25 tick=289317 note doer restarted
  26 tick=289521 mode SAFE->AI reason=OK
  ```

## Limits

- **Virtualised timing.** The worst gap between two guard cycles is 2-3 ms in
  every scenario, *including the quiet one*: it is the virtual machine's timer
  (QEMU on a Windows host), not the load. The guard merges a late timer tick
  into the open cycle (`ticks_coalesced`, 2-7 per run) rather than running two
  cycles back to back. On real hardware these gaps should be far smaller; this
  setup cannot show that.
- A load *above the guard's* priority (61+) would starve the guard too. That
  is a system configuration error, and on a real system the guard's priority
  is chosen to sit above everything except the kernel's own threads.
- The guard's supervisor thread runs at priority 10, so under a load above 10
  restarting the AI waits until the load ends. The robot is held by the safe
  controller meanwhile, and a restarted AI at priority 40 would be starved
  anyway.

Reproduce: deploy (`scripts/deploy.sh`), then run the four scenarios with
`bs_load -t 8 -p 10 -s 20`, `-t 3 -p 50`, `-t 8 -p 50` on the target.
