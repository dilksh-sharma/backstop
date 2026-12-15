# Backstop

[![ci](https://github.com/dilksh-sharma/backstop/actions/workflows/ci.yml/badge.svg)](https://github.com/dilksh-sharma/backstop/actions/workflows/ci.yml)
![QNX 8.0](https://img.shields.io/badge/QNX-8.0-0045BB)
![Fault campaign: 0 falls in 2,000 trials](https://img.shields.io/badge/fault_campaign-0_falls_in_2%2C000-2ea043)
![Red team: 0 falls in 1,000 attacks](https://img.shields.io/badge/red_team-0_falls_in_1%2C000-2ea043)
![Exhaustive check: 2,952 states hold](https://img.shields.io/badge/exhaustive_check-2%2C952_states_hold-2ea043)
![Licence: Apache 2.0](https://img.shields.io/badge/licence-Apache_2.0-5D6B7A)

![The Backstop dashboard replaying a run recorded on QNX 8.0: the AI crashes, hangs, outputs NaN, the robot is shoved and the AI turns malicious; the guard takes over each time and the robot never falls.](docs/media/demo.gif)

*Recorded on QNX 8.0, shown in real time: the AI crashes, hangs, outputs
garbage, the robot is shoved, then the AI turns malicious. The guard covers
every one and the robot never falls. [Replay the whole run in your browser.](https://dilksh-sharma.github.io/backstop/)*

A runtime safety layer for AI-controlled machines on **QNX 8.0**. A neural
network drives a robot; Backstop guarantees that a crash, hang, late answer or
unsafe output from the network never reaches the actuators, and that a bad
model update is caught and rolled back while the robot keeps running.

It is the Simplex architecture (untrusted AI controller + simple trusted
controller + a guard that picks between them every cycle) built natively on
the QNX microkernel: message passing, pulses, timers and a resource manager
instead of a hypervisor.

> Built for the QNX Global Hackathon (Robotics & Medical). Runs on QNX 8.0.

- **Demo video (under 3 min):** _YouTube link added before submission_
- **Try it in your browser, nothing to install:** <https://dilksh-sharma.github.io/backstop/>.
  It replays a guided-demo run recorded on QNX 8.0 ([`www/recordings/demo.json`](www/recordings/demo.json)),
  through the same dashboard code that runs against the live target.
- **Codelab:** [docs/TUTORIAL.md](docs/TUTORIAL.md): hard deadlines on an untrusted process with QNX message passing.
- **Category:** Robotics & Medical. **Target:** QNX SDP 8.0, x86_64 under QEMU. **Toolchain:** `qcc -Vgcc_ntox86_64`.

## For judges

| Criterion | Where to look |
|---|---|
| **Technological implementation** | Four C processes on QNX-native APIs: a 1 kHz guard driven by kernel timer pulses ([`backstopd.c`](src/guard/backstopd.c)), the AI held by an unreplied `devctl` until the guard releases it, death detected by `_NTO_CHF_DISCONNECT` with no heartbeat, a resource manager at `/dev/backstop/*`, and a secpol type that keeps the AI off the motor. Measured on QNX: [qnx-results](docs/qnx-results.md), [timing under CPU load](docs/timing-under-load.md), [security](docs/security.md). |
| **Design** | `make -f qnx.mk` builds it and one command deploys and starts it on any QNX target over ssh (`scripts/deploy.sh`); a live dashboard with fault buttons; a guided demo replayable [in the browser](https://dilksh-sharma.github.io/backstop/); every simulation result reproducible with one `make` target (`test`, `verify`, `campaign`, `compare`, `guard`). Limits are stated next to each result. |
| **Potential impact** | Updating the AI in a fielded robot or medical device without betting the patient or the machine on it ([why this matters](#why-this-matters)). No unchecked AI action reaches the motor, and a bad or unsigned update is refused or rolled back. In the same 1,000 simulated trials the robot falls 300 times without a guard, 200 with a watchdog and 0 with Backstop ([comparison](#backstop-vs-no-guard-vs-a-watchdog)). |
| **Innovation & AI creativity** | The AI is treated as an adversary, not just a fault: a [red team](docs/red-team.md) that knows the guard found a real bug (cart driven 3.7 m on a 2 m track), now fixed. Model updates are Ed25519-signed and must pass a probation band before they take over. The guard's decision logic is [checked exhaustively](#checked-exhaustively-not-just-tested), not only tested; that also found a real bug. |
| **Codelab** | [docs/TUTORIAL.md](docs/TUTORIAL.md): hard deadlines on an untrusted process with QNX message passing. |

## Why this matters

A surgical robot, an infusion pump or a ventilator can benefit from a learned
controller, and that controller will need updates after it ships. In the US,
the FDA's [final guidance on predetermined change control plans](https://www.federalregister.gov/documents/2024/12/04/2024-28361/marketing-submission-recommendations-for-a-predetermined-change-control-plan-for-artificial)
(December 2024) describes how a manufacturer can plan AI model changes in
advance, with the methods to validate and implement them, instead of making a
new submission for each one. Such a plan still needs an answer to "what
happens on the device if the new model is wrong?".

Backstop is one such answer: signed models only, probation inside a tighter
limit, automatic rollback, and a fallback that takes over within one control
cycle. The safety argument rests on the guard and the safe controller, which
rarely change, and not on the network, which does.

That argument needs a real-time OS underneath. The guard must run on time
whatever the AI does (fixed priorities), must learn of the AI's death from the
kernel and not from a timeout (disconnect pulses), and must be impossible to go
around (process isolation and a security policy). QNX provides all three.

Backstop is a prototype on a simulated balancing robot. It is not a medical
device and is not certified for any use.

## Where to look

Every claim maps to code you can read and output you can reproduce.

| Claim | Code | Output / proof |
|---|---|---|
| It runs on QNX 8.0 | [`qnx.mk`](qnx.mk) (`qcc -Vgcc_ntox86_64`), [`scripts/qemu-image.sh`](scripts/qemu-image.sh) (`mkqnximage`) | `uname -a` and `pidin` in [docs/qnx-results.md](docs/qnx-results.md); the dashboard chip reads `QNX 8.0` (`platform qnx` in `/dev/backstop/stats`) |
| A 1 kHz loop driven by kernel timers, not sleeps | `main()` in [`src/guard/backstopd.c`](src/guard/backstopd.c): `timer_create` + `SIGEV_PULSE_INIT` for the tick and the deadline; `on_tick()`, `on_deadline()` | `cycle_interval_us` histogram in `/dev/backstop/stats` |
| The AI is blocked until the guard releases it, one message per cycle | `io_devctl()` holds the doer's `devctl` reply; `reply_state()` releases it with `MsgReply`; client side in `main()` of [`src/doer/doer.c`](src/doer/doer.c) | `ai_latency_us` histogram; AI answer mean 6.7 µs on QNX |
| A dead AI is detected by the kernel, with no heartbeat | `ChannelCreate(_NTO_CHF_DISCONNECT \| _NTO_CHF_UNBLOCK \| _NTO_CHF_FIXED_PRIORITY)` in `main()`; `io_close_ocb()`, `io_unblock()` | `DEAD` in `/dev/backstop/events` in the same cycle as `slay -s KILL doer` |
| The four checks and the model probation | `bs_guard_decide()` in [`src/core/guard_core.c`](src/core/guard_core.c) | `reason_count` in `/dev/backstop/stats`; 519 checks in [`tests/test_core.c`](tests/test_core.c) (`make test`) |
| The safe region is computed, not hand-tuned | LQR + Lyapunov envelope in [`src/core/safe_ctl.c`](src/core/safe_ctl.c) | invariance checked from 300 boundary states on the nonlinear plant (`make test`) |
| The guard supervises and restarts the AI | `supervisor_thread()`: `posix_spawn` with `secpol_posix_spawnattr_settypeid(…, "doer")` | restart times in [docs/qnx-results.md](docs/qnx-results.md) |
| The plant is a separate process only the guard may command | [`src/plant/plantd.c`](src/plant/plantd.c): `name_attach`, `MsgReceive` | `bs_attack` result below |
| A compromised AI can't go around the guard | `permitted()` in backstopd (`secpol_check_permission`); [`policy/backstop.secpol`](policy/backstop.secpol); [`tools/bs_attack.c`](tools/bs_attack.c) | `on -T doer_t bs_attack`: 0 of 5 attempts allowed ([docs/security.md](docs/security.md)) |
| If the guard itself dies or hangs, the robot is still held | `main()` in [`src/plant/plantd.c`](src/plant/plantd.c): `TimerTimeout(… _NTO_TIMEOUT_RECEIVE …)`, `_PULSE_CODE_DISCONNECT`; QNX's System Launch and Monitor (`slm`) restarts the guard, configured by [`scripts/backstop-start.sh`](scripts/backstop-start.sh) | `slay -s KILL backstopd` → `guard restarted: driver held robot 10 ms` |
| No input sequence gets an unsafe action past the guard | [`tools/bs_verify.c`](tools/bs_verify.c) explores every reachable state of `bs_guard_decide()` (the real code) under every per-tick input | `make verify`: 2,952 states, 76,752 transitions, 9 properties hold; it found a real bug, fixed in [`guard_core.c`](src/core/guard_core.c) ([below](#checked-exhaustively-not-just-tested)) |
| Only models signed with the release key are loaded | Ed25519 / SHA-512 in [`src/core/ed25519.c`](src/core/ed25519.c) (every constant derived by [`tools/gen_crypto_consts.py`](tools/gen_crypto_consts.py)); `bs_model_verify()` in [`src/core/signing.c`](src/core/signing.c); `backstopd -K`; [`tools/bs_sign.c`](tools/bs_sign.c) | `load tampered.bsnn` → `model refused: bad signature` on QNX; RFC 8032 vectors + 200 random cross-checks against pyca/cryptography (`tools/check_ed25519.py`, run in CI) |
| Even a malicious AI that knows the guard can't make it fall | [`src/core/adversary.c`](src/core/adversary.c): five white-box attacks; `fault evil…` in `/dev/backstop/ctl`; `bs_campaign --redteam` | QNX: every attack reaches exactly 100% of the envelope and no further; host: 1,000 attack trials, 0 falls ([docs/red-team.md](docs/red-team.md)). It found a real bug, fixed in [`safe_ctl.c`](src/core/safe_ctl.c) |
| The guard keeps its 1 ms cycle when other programs hog the CPU | QNX priorities: guard 60, AI 40, rest 10; [`tools/bs_load.c`](tools/bs_load.c) | 8 threads above the AI on all 4 CPUs: AI starved for 20 s, guard cycle mean 1.001 ms, robot held, worst tilt 0.036 rad ([docs/timing-under-load.md](docs/timing-under-load.md)) |
| Without Backstop the robot falls | [`tools/bs_campaign.c`](tools/bs_campaign.c) `--compare` | [Backstop vs. no guard vs. a watchdog](#backstop-vs-no-guard-vs-a-watchdog) below |

## Results

Measured on QNX 8.0 (x86_64 under QEMU); details in [docs/qnx-results.md](docs/qnx-results.md):

- Every fault injected on the target was handled: crash, hang, kill, NaN
  output, slow answers, push, and broken / corrupt / tampered / too-slow model
  updates.
  The good update was promoted, and the robot never fell.
- AI answer time: mean 6.7 µs, max 243 µs against a 400 µs deadline; AI in
  control 98.8% of a quiet run.
- Host fault campaign: 10 scenarios × 100 trials, clean and with injected
  system jitter. 2,000 trials: every bad update rejected, every good update
  promoted, zero falls ([docs/fault-campaign-host.md](docs/fault-campaign-host.md)).
- Red team: a malicious AI that knows the guard's model attacks for 20 s.
  1,000 trials, 0 falls; on QNX every attack is held at the edge of the
  recoverable region ([docs/red-team.md](docs/red-team.md)).
- Under CPU load: 8 spinning threads below the AI's priority change nothing
  (all 21,194 answers on time); 8 above it starve the AI for 20 s and the
  guard holds the robot on its 1 ms cycle ([docs/timing-under-load.md](docs/timing-under-load.md)).
- Under the QNX security policy, a process with the AI's type gets 0 of 5
  attempts to bypass the guard: it can't reach the robot, write operator
  commands, read the guard's state, or create paths. Not even root's shell
  can drive the robot; only the guard can ([docs/security.md](docs/security.md)).

## Backstop vs. no guard vs. a watchdog

Is the guard doing the work? `make compare` runs the same 1,000 trials (10
faults × 100, same seeds, same injection moments) three times: with **no
guard** (the motor applies whatever the AI sends and holds the last command
when it goes quiet), with a **standard 100 ms watchdog** (motor stops while
the AI is silent, AI killed and restarted after 100 ms), and with
**Backstop**. Robot falls:

| Fault | No guard | Watchdog | **Backstop** |
|---|---|---|---|
| AI hangs | 100/100 | 0/100 | **0/100** |
| Update: model missing gyro input | 100/100 | 100/100 | **0/100** |
| Update: model too slow | 100/100 | 100/100 | **0/100** |
| Crash, NaN burst, slow burst, shove, corrupt file, tampered file, good update | 0/700 | 0/700 | **0/700** |
| **Total** | **300/1000** | **200/1000** | **0/1000** |

With injected system jitter (`-j 0.0005`, the rate measured on QNX under
QEMU) the totals are 300, 199 and **0**. A watchdog fixes hangs; only
probation catches a bad model, and it is rolled back before its motion uses
more than 30% of the recoverable region. Full tables:
[docs/fault-campaign-host.md](docs/fault-campaign-host.md#backstop-vs-no-guard-vs-a-watchdog).

## Who guards the guard?

The guard is one process, so what happens when *it* crashes or hangs? On QNX
that is an ordinary process fault, and Backstop treats it like one:

- **The motor driver notices.** `plantd` waits for each command with
  `TimerTimeout()` on `MsgReceive()`. After 5 ms of silence (guard dead,
  hung or stalled) the driver holds the robot with its own last-line
  stabiliser, synthesised independently from the plant model, and keeps
  physics on the wall clock.
- **The kernel frees the motor.** When the dead guard's connection closes,
  the disconnect pulse releases the plant, so only the *restarted* guard can
  take over (`src/plant/plantd.c`).
- **The guard comes back.** QNX's System Launch and Monitor (`slm`) starts
  plantd, the guard and the dashboard in order, each with its security type,
  and restarts whichever dies ([`scripts/backstop-start.sh`](scripts/backstop-start.sh)).
  slm itself runs as `slm_t`, which may start those three types and not the
  AI's. The new guard restarts the AI with the last trusted model and logs
  how long the driver held the robot.

Measured on QNX 8.0 ([docs/qnx-results.md](docs/qnx-results.md#who-guards-the-guard)):
`slay -s KILL backstopd`, three times → driver held the robot for 10, 11 and
9 ms until slm's new guard took over (1,025 ms with the shell loop it
replaced); `slay -s STOP` for 2 s → held 2,021 ms; robot upright every time. In simulation (`make guard`, 100 trials per row, guard killed at a
random moment):

| Guard down for | Motor holds last command: fell | **Driver fallback: fell** |
|---|---|---|
| 100 ms | 0/100 | **0/100** |
| 1 s | 96/100 | **0/100** |
| 5 s | 100/100 | **0/100** |

## Checked exhaustively, not just tested

Tests and campaigns sample behaviour. `make verify` instead explores *every*
state the guard's decision code can reach. [`tools/bs_verify.c`](tools/bs_verify.c)
drives the real `bs_guard_decide()` breadth-first with every possible
per-tick input: AI dead or late; an answer from any of three models
(stable, on probation, rolled back) that is well inside the envelope,
outside the tighter probation band, leaving the envelope, over the motor
limit, NaN or infinite; plus operator loads, force-SAFE and AI restarts. It
continues until no new state appears, and on every transition an independent
monitor checks nine properties, including:

- an AI action reaches the motor only if it is finite, within the limit and
  keeps the robot inside the recoverable envelope (a model on probation:
  inside the tighter band), and never while the operator forced SAFE;
- control returns to the AI only after N consecutive clean answers;
- the AI is killed exactly when it has been late N ticks in a row;
- a model is promoted only after N clean answers of its own, never after a
  bad one;
- a rolled-back model never drives the robot again as a trusted model.

Result: 2,952 reachable states and 76,752 transitions; all properties hold,
across 256 threshold settings (largest: 6,544 states). Counters are capped
above their thresholds to keep the space finite. A 2-million-tick random
walk checks that the capped guard decides exactly like the uncapped one.

**It found a bug the unit tests and 2,000 campaign trials had missed.** The guard
remembered only the *last* rolled-back model. In 6 steps the checker
produced: model 2 rolled back, model 3 rolled back, model 3 retried, then
model 2 answers and drives the robot while model 3 is on probation. That
answer was still envelope-checked, so the robot was never at risk, but it
broke the promise that a rolled-back model needs an operator to come back.
Now the guard keeps a set of revoked models (the last 8) and, during probation, refuses
answers from any model other than the stable one and the candidate. The
counterexample is a regression test in `tests/test_core.c`.

## How it works

```
             /dev/backstop/doer (devctl, reply held until next tick)
   doer  ────────────────────────────────────────────►  backstopd  ──MsgSend──►  plantd
 (AI, MLP)  ◄──── state s_k + commands ───────────────  (guard, 1 kHz)  ◄── s_k ── (robot sim)
                                                          │
                     /dev/backstop/stats  events  ctl  ◄──┘  (low-priority mgmt thread)
```

Every millisecond the guard sends the last decision to the plant, replies to
the AI's waiting message with the new state (which starts the AI's compute),
and arms a 400 µs deadline. Whichever comes first, the AI's action or the
deadline pulse, goes through four checks:

| Check    | Trigger                                              | Reason     |
|----------|------------------------------------------------------|------------|
| Liveness | the AI's connection closed                           | `DEAD`     |
| Timing   | deadline pulse beat the action                       | `DEADLINE` |
| Range    | not finite, or beyond the motor limit                | `RANGE`    |
| Envelope | predicted next state leaves the recoverable region   | `ENVELOPE` |

Any failure uses the safe controller's action and switches to `SAFE`; the AI
earns control back after 200 consecutive clean proposals.

**The recoverable region is computed, not hand-tuned.** The safe controller
is an LQR synthesised at start-up from the plant model. The envelope is the
Lyapunov sublevel set `{z : zᵀPz ≤ c}` with `c` chosen so that inside it the LQR
never saturates and the cart never reaches the end of the track, which makes it invariant: any state the guard admits,
the safe controller can recover. The test suite checks this on the
*nonlinear* plant from 300 random boundary states.

**Safe model updates.** `load <model>` on the control path: the guard
validates the file (format + CRC) before the AI ever sees it, then runs the
new model on probation (canary) for 10 s. During probation the model must
keep the robot's motion inside 30% of the recoverable region, so a subtly wrong model
is caught long before it nears the real edge. Any failure rolls back to the
last promoted model; a clean probation promotes it. A model that never
answers in time is rolled back on its first missed deadline, while isolated
system-caused misses are tolerated.

## Repository layout

| Path | What |
|------|------|
| `src/core/` | Portable C: plant model, safe controller + envelope, guard decision logic, MLP, histograms, host simulator |
| `src/guard/backstopd.c` | QNX guard: resource manager, pulses, timers, supervisor |
| `src/doer/doer.c` | QNX AI process (untrusted) |
| `src/plant/plantd.c` | QNX robot simulator |
| `tools/train.py` | Trains the demo models (numpy only) |
| `tools/bs_sim.c` | Host simulation of the full fault campaign |
| `models/` | `v1` (ships), `v2` (good upgrade), `v3_nogyro` (unsafe), `v4_heavy` (too slow), `corrupt` (bad CRC), `tampered` (weights edited, CRC recomputed, v2's signature attached); `*.sig` Ed25519 signatures |
| `keys/release.pub` | Release public key the guard trusts (`keys/*.key` is never committed) |
| `tools/bs_sign.c` | `keygen`, `sign`, `verify` for model releases |
| `tests/test_core.c` | Unit + end-to-end tests |
| `tools/bs_attack.c` | Plays a compromised AI; shows what the security policy blocks |
| `policy/` | QNX security policy: `backstop.secpol` (hand-written) + `system.secpol` (base) |
| `tools/bs_campaign.c` | Measured fault campaign; results in [docs/fault-campaign-host.md](docs/fault-campaign-host.md) |
| `tools/bs_verify.c` | Exhaustive state-space check of the guard decision logic (`make verify`) |
| `src/core/adversary.c` | Red team: a malicious AI that knows the guard's model ([docs/red-team.md](docs/red-team.md)) |
| `tools/bs_load.c` | CPU load generator for the timing test ([docs/timing-under-load.md](docs/timing-under-load.md)) |
| `src/web/bs_web.c`, `www/` | Dashboard server and page (runs on QNX or the host) |
| `scripts/` | QEMU image build, deploy to target, start on target |
| `docs/OVERVIEW.md` | Plain-language guide to the whole project |
| `docs/qnx-results.md` | What was measured on QNX 8.0 |
| `docs/security.md` | The security policy, how it was built, what it blocks |
| `docs/TUTORIAL.md` | Codelab: hard deadlines on an untrusted process with QNX message passing |
| `docs/VIDEO.md` | Demo video shot list |

## Build and run

### Host (Linux / WSL): logic, tests, simulation

```sh
make            # core library, simulator, tests
make test       # 519 checks
make verify     # exhaustive check of the guard logic: every reachable state
make sim        # full demo fault campaign, trace in build/host/trace.csv
make campaign   # measured fault campaign -> markdown table
make compare    # same trials with no guard, a watchdog, and Backstop
make guard      # the guard itself dies: with and without the driver fallback
build/host/bs_campaign -n 100 --redteam --md   # malicious AI that knows the guard
make replay     # no build, no QNX: dashboard replays a run recorded on QNX 8.0
make web        # dashboard on http://localhost:8080/ against a live simulation
make models     # retrain models (python3 + numpy)
```

### Dashboard

`bs_web` serves `www/index.html` and a small HTTP API. On the QNX target it
reads `/dev/backstop/stats` and `/dev/backstop/events` and writes
`/dev/backstop/ctl` like any other client; with `--sim` it runs the whole
loop in-process instead, so the dashboard works without a target. Both
produce the same text formats (`src/core/report.c`).

**Guided demo:** the *Guided demo* button (or key `D`, or opening `/?demo`)
runs every fault in order with on-screen captions, in about one minute: crash,
hang, NaN burst, push, a malicious AI, then the broken, corrupt, tampered,
too-slow and good model updates.

### QNX 8.0 target (QEMU x86_64)

Requires QNX SDP 8.0 (free non-commercial licence from myQNX) and
`qemu-system-x86_64` on a Linux host (WSL2 works).

```sh
source ~/qnxsdp/qnxsdp-env.sh
make qnx                       # -> build/qnx-x86_64/{backstopd,doer,plantd,bs_web}
scripts/qemu-image.sh --secure # build + boot the QNX 8.0 VM with the security policy enforced
scripts/deploy.sh              # copy to /data/backstop and start
```

`backstop-start.sh` starts `plantd`, `backstopd` (which spawns and supervises
`doer`) and the dashboard on port 8080. On the target:

```sh
cat /dev/backstop/stats
echo "fault crash" > /dev/backstop/ctl
echo "load /data/backstop/models/v3_nogyro.bsnn" > /dev/backstop/ctl
cat /dev/backstop/events
```

## Control commands (`/dev/backstop/ctl`)

```
deadline <us>                 set the AI response budget
force safe | force auto       pin SAFE mode / release it
fault crash|hang|nan|slow [n] inject a doer fault (n ticks)
fault evil[-tilt|-drift|-chatter|-breakout] [n]   malicious AI (docs/red-team.md)
stats reset                   start the counters and peaks from zero
push <rad/s>                  shove the robot
load <path.bsnn>              hot-swap the model (canary + rollback)
reset                         reset the plant to upright
```

## License

Apache-2.0. See [LICENSE](LICENSE).
