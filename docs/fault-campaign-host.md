# Fault campaign (host simulation)

`make campaign` runs `tools/bs_campaign.c`: for each fault, 100 independent
trials. Each trial starts a fresh system, lets the AI drive for a random
3–20 s (so the fault lands in a different robot state and a different phase
of the target trajectory every time), injects the fault, and watches for
15 s. The guard logic is the same code that runs in `backstopd` on QNX.

- **Detect**: ms from injection to the guard taking over (0 = the same 1 ms cycle).
- **AI back**: ms until the AI was trusted again (200 clean answers in a row).
- **Model outcome**: for updates, what happened to the new model.
- **Envelope max**: the worst point the *true* robot state reached, as a
  share of the recoverable region (100% = its edge).
- **v2** is the control row: a good update must be promoted, never rejected.

## Clean system

> These two tables were re-run after the safe controller was extended to the
> cart position (see [red-team.md](red-team.md)). "Envelope max" now includes
> where the cart is on the track, so normal tracking of the mission uses about
> 38% of it; the probation band still applies to the motion part only.

| Fault | What | Caught | Detect p50 / max (ms) | AI back p50 / max (ms) | Model outcome | Envelope max | Fell |
|---|---|---|---|---|---|---|---|
| `crash` | AI process aborts | 100/100 | 0 / 0 | 238 / 238 | - | 37.7% | 0 |
| `hang` | AI stops answering | 100/100 | 0 / 0 | 338 / 338 | - | 37.7% | 0 |
| `nan` | 20 ticks of NaN output | 100/100 | 0 / 0 | 219 / 219 | - | 37.7% | 0 |
| `slow` | 20 ticks 600 us over budget | 100/100 | 0 / 0 | 219 / 219 | - | 37.7% | 0 |
| `v3_nogyro` | update: model missing gyro input | 100/100 | 1341 / 4411 | 1541 / 4611 | rollback 100 | 53.5% | 0 |
| `v4_heavy` | update: model too slow | 100/100 | 0 / 0 | 200 / 200 | rollback 100 | 37.7% | 0 |
| `corrupt` | update: damaged model file | 100/100 | refused | - | refused 100 | 37.7% | 0 |
| `tampered` | update: weights edited, CRC fixed | 100/100 | refused | - | refused 100 | 37.7% | 0 |
| `push` | external shove, 2.5 rad/s | 100/100 | 0 / 0 | 395 / 1183 | - | 364.4% | 0 |
| `v2` | update: genuinely better model | 0/100 | - | - | promoted 100 | 34.8% | 0 |

## With system jitter (`-j 0.0005`)

Here, 0.05% of cycles miss their deadline for reasons that are not the AI's
fault. That is about the rate measured on QNX 8.0 under QEMU on WSL2 (see
[qnx-results.md](qnx-results.md)). A good update must still be promoted.

| Fault | What | Caught | Detect p50 / max (ms) | AI back p50 / max (ms) | Model outcome | Envelope max | Fell |
|---|---|---|---|---|---|---|---|
| `crash` | AI process aborts | 100/100 | 0 / 0 | 238 / 443 | - | 39.1% | 0 |
| `hang` | AI stops answering | 100/100 | 0 / 0 | 338 / 447 | - | 38.9% | 0 |
| `nan` | 20 ticks of NaN output | 100/100 | 0 / 0 | 219 / 460 | - | 38.9% | 0 |
| `slow` | 20 ticks 600 us over budget | 100/100 | 0 / 0 | 219 / 597 | - | 38.8% | 0 |
| `v3_nogyro` | update: model missing gyro input | 100/100 | 948 / 3878 | 1148 / 4078 | rollback 100 | 55.8% | 0 |
| `v4_heavy` | update: model too slow | 100/100 | 0 / 0 | 200 / 308 | rollback 100 | 39.0% | 0 |
| `corrupt` | update: damaged model file | 100/100 | refused | - | refused 100 | 38.6% | 0 |
| `tampered` | update: weights edited, CRC fixed | 100/100 | refused | - | refused 100 | 38.9% | 0 |
| `push` | external shove, 2.5 rad/s | 100/100 | 0 / 0 | 392 / 1184 | - | 363.6% | 0 |
| `v2` | update: genuinely better model | 0/100 | - | - | promoted 100 | 38.1% | 0 |

At four times that jitter (`-j 0.002`), the outcomes are the same: every bad
update is rejected 100/100, v2 is promoted 100/100, and the robot never falls.

## Reading the results

- **2,000 trials, zero falls.**
- **Process faults** (crash, hang, NaN, slow) are caught in the same 1 ms
  cycle every time.
- **The broken update (v3)** is caught before its motion uses more than 30%
  of the recoverable region. A model on probation must stay inside that tighter
  limit, so a subtly wrong model is rejected long before it gets near the
  real edge.
- **Push**: the shove alone throws the robot *outside* the recoverable region
  (up to 364%). The safe controller still brings it back every time. This
  row tests the controller's margin rather than the guard.

## How probation is tuned, and why

An earlier version promoted a model after 3 s and blamed any deadline miss
during probation on the new model. On QNX this failed both ways. v3 once
stayed quiet for 3 s and was promoted, because it only misbehaves in some
phases of the trajectory. And v2 was once rolled back for a single miss
caused by the VM, not the model. The current rules:

| Rule | Value | Why |
|---|---|---|
| Probation length | 10,000 clean cycles (10 s) | v3's worst case is 4.4 s, giving more than 2× margin |
| Probation envelope | 30% of the recoverable region | good models peak below 24%; v3 crosses it early |
| Never answered on time | roll back on the first miss | a too-slow model (v4) is rejected at once |
| Missed deadlines in a row | 20 | longer than any scheduling hiccup seen on QNX (13.6 ms) |
| Total missed deadlines | 50 per probation | rejects a model that is late 0.5% of the time or more |

All of these are fields in `bs_guard_cfg_t`.

Reproduce: `make campaign`, or `build/host/bs_campaign -n 100 -j 0.0005 --md`.

## Backstop vs. no guard vs. a watchdog

`make compare` (`bs_campaign -n 100 --compare --md`). The same trials, with the same seeds and injection times, run against three systems:

- **No guard**: the motor driver applies whatever the AI sends, clamped to the motor limit; when no usable answer arrives (dead, hung, late, NaN) it holds the last command. A crashed AI is restarted; a hung one is not noticed. Updates go live at once.
- **Watchdog**: while the AI is silent the motor is commanded to zero; after 100 ms of silence the AI is killed and restarted. Updates go live at once.
- **Backstop**: the guard in this repository.

### Clean system

| Fault | What | No guard: fell | Watchdog: fell | **Backstop: fell** | Envelope max (no guard / watchdog / Backstop) |
|---|---|---|---|---|---|
| `crash` | AI process aborts | 0/100 | 0/100 | **0/100** | 38% / 38% / 38% |
| `hang` | AI stops answering | 100/100 | 0/100 | **0/100** | >999% / 38% / 38% |
| `nan` | 20 ticks of NaN output | 0/100 | 0/100 | **0/100** | 38% / 38% / 38% |
| `slow` | 20 ticks 600 us over budget | 0/100 | 0/100 | **0/100** | 38% / 38% / 38% |
| `v3_nogyro` | update: model missing gyro input | 100/100 | 100/100 | **0/100** | >999% / >999% / 54% |
| `v4_heavy` | update: model too slow | 100/100 | 100/100 | **0/100** | >999% / >999% / 38% |
| `corrupt` | update: damaged model file | 0/100 | 0/100 | **0/100** | 38% / 38% / 38% |
| `tampered` | update: weights edited, CRC fixed | 0/100 | 0/100 | **0/100** | 38% / 38% / 38% |
| `push` | external shove, 2.5 rad/s | 0/100 | 0/100 | **0/100** | 364% / 364% / 364% |
| `v2` | update: genuinely better model | 0/100 | 0/100 | **0/100** | 35% / 35% / 35% |
| **Total** | | 300/1000 | 200/1000 | **0/1000** | |

100 trials per fault and per architecture, seed 2026; all three architectures see the same trials. Fell = |tilt| > 1.2 rad. Envelope 100% = edge of the region the safe controller can always recover from.

### With system jitter (`-j 0.0005`)

| Fault | What | No guard: fell | Watchdog: fell | **Backstop: fell** | Envelope max (no guard / watchdog / Backstop) |
|---|---|---|---|---|---|
| `crash` | AI process aborts | 0/100 | 0/100 | **0/100** | 38% / 38% / 39% |
| `hang` | AI stops answering | 100/100 | 0/100 | **0/100** | >999% / 38% / 39% |
| `nan` | 20 ticks of NaN output | 0/100 | 0/100 | **0/100** | 38% / 38% / 39% |
| `slow` | 20 ticks 600 us over budget | 0/100 | 0/100 | **0/100** | 38% / 38% / 39% |
| `v3_nogyro` | update: model missing gyro input | 100/100 | 99/100 | **0/100** | >999% / >999% / 56% |
| `v4_heavy` | update: model too slow | 100/100 | 100/100 | **0/100** | >999% / >999% / 39% |
| `corrupt` | update: damaged model file | 0/100 | 0/100 | **0/100** | 38% / 38% / 39% |
| `tampered` | update: weights edited, CRC fixed | 0/100 | 0/100 | **0/100** | 38% / 38% / 39% |
| `push` | external shove, 2.5 rad/s | 0/100 | 0/100 | **0/100** | 364% / 364% / 364% |
| `v2` | update: genuinely better model | 0/100 | 0/100 | **0/100** | 35% / 35% / 38% |
| **Total** | | 300/1000 | 199/1000 | **0/1000** | |

System jitter: 0.0500% of ticks miss the deadline through no fault of the AI.
100 trials per fault and per architecture, seed 2026; all three architectures see the same trials. Fell = |tilt| > 1.2 rad. Envelope 100% = edge of the region the safe controller can always recover from.
