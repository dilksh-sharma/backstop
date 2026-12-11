# Backstop: what we are building, and why

A plain-language guide to the project: the problem, how the system works, how
it uses QNX, what the demo shows, and where the idea goes beyond a hackathon.

Written 13 November 2026. Submission deadline: 15 December 2026, 2:00 pm
Eastern (16 December, 00:30 IST).

---

## 1. The problem

Companies want neural networks to control physical machines: robots, cars,
drones, industrial arms, medical devices. Neural networks are very good at
messy real-world tasks, but they have properties that are unacceptable on a
machine that can hurt someone:

| Failure | What it looks like |
|---|---|
| **Wrong output** | On an input unlike its training data, the network outputs something confidently wrong, or outright garbage such as `NaN`. |
| **Late output** | A bigger model, a busy CPU or a memory hiccup, and the answer arrives after the machine needed it. |
| **No output** | The process crashes or hangs. |
| **Bad update** | A new model passed every offline test but behaves worse on the real machine. |

You cannot *prove* what a neural network will do on every input. That is the
main reason AI control is so hard to certify for safety-critical products,
and why updating a model on a deployed machine is treated as a risky event.

## 2. The idea

**Backstop does not try to make the AI trustworthy. It assumes the AI is
untrusted and puts a guard between it and the motors.**

This is a known pattern from safety research called the **Simplex
architecture**. It has three parts:

1. **The AI controller (untrusted)** is a neural network: high performance,
   no guarantees.
2. **The safe controller (trusted)** is a simple, classical controller whose
   behaviour is mathematically proven. It is not clever; it can only keep the
   machine safe (here: stand upright and stop).
3. **The guard** runs every cycle and decides which of the two gets to command
   the machine.

The AI is in charge as long as it behaves. The moment it doesn't, the safe
controller takes over within the same control cycle.

## 3. The demo machine

A **simulated two-wheeled self-balancing robot**, like a small Segway. It is
an inverted pendulum, so it falls over within a fraction of a second without
active control. That makes it a good test: a single bad command shows up
immediately.

- State: wheel position `x`, speed `ẋ`, body tilt `θ`, tilt rate `θ̇`.
- Command: motor force `u`, limited to ±10 N.
- The **AI's job**: follow a moving target along a 4-metre track while
  balancing.
- The **safe controller's job**: stand upright and stop. It ignores the
  target.

You can therefore always see who is in charge: when the robot follows the
purple target marker, the AI is driving; when it stops and just balances, the
safe controller is.

There is no physical hardware in the baseline plan. The robot runs as a
physics simulation, a separate QNX process, inside a QNX virtual machine
(QEMU).

## 4. How one control cycle works

The guard runs at **1 kHz**: one decision every millisecond.

```
 tick k                                                         tick k+1
   │                                                               │
   ├─ send last decision to the robot, get its new state s_k       │
   ├─ reply to the AI's waiting message with s_k  ──► AI starts computing
   ├─ arm a 400 µs deadline timer                                  │
   │        … whichever comes first …                              │
   ├─ AI's answer arrives   ──or──   deadline expires              │
   ├─ run the four checks, pick AI action or safe action           │
   └─ record what happened                                         │
                                                                   └─ decision reaches the robot
```

The AI never talks to the robot. It only talks to the guard, with one
blocking message per cycle: it sends its answer for tick k, and the guard's
reply (held until tick k+1) carries the next state. The reply is what starts
the AI's next computation, so the AI cannot run ahead or flood the guard.

## 5. The four checks

Every AI answer is checked in this order. The first failure decides.

| # | Check | Fails when | Reason code |
|---|---|---|---|
| 1 | **Liveness** | the AI's connection closed (process died) | `DEAD` |
| 2 | **Timing** | the deadline expired before the answer arrived | `DEADLINE` |
| 3 | **Range** | the answer is not a finite number, or exceeds the motor limit | `RANGE` |
| 4 | **Envelope** | applying it would leave the *recoverable region* | `ENVELOPE` |

Two extra codes exist: `FORCED` (an operator pinned safe mode) and `REVOKED`
(an answer from a model not allowed to drive: one that was rolled back, or a
third model while another is on probation).

**Any failure** means the safe controller's action is used for that
millisecond and the mode becomes `SAFE`.

**Hysteresis:** the AI only gets control back after **200 consecutive clean
answers** (0.2 s). While in SAFE mode the guard keeps checking the AI's
answers in the background, so it knows when the AI is behaving again. This
stops control from flapping back and forth.

## 6. The recoverable region (the clever part)

Check 4 asks: *if we apply this command, can we still save the robot?*

A naive implementation would use a hand-picked limit like "tilt must stay
under 20°". That is neither necessary nor sufficient: a robot at 10° falling
fast may be unrecoverable, while one at 25° moving upright is fine.

Backstop computes the region from the physics instead:

1. At start-up it builds the safe controller as an **LQR** (linear quadratic
   regulator, the standard optimal controller for this kind of system) from
   the robot's equations of motion.
2. LQR comes with an "energy-like" function `V(state)` that the safe
   controller always decreases.
3. The recoverable region is every state where `V ≤ c`. The level `c` is
   chosen as large as possible such that, everywhere inside, the safe
   controller never needs more force than the motor has.

Inside that region the safe controller is never saturated and `V` only goes
down, so **once inside, the robot never leaves it under the safe
controller**. So if the guard only ever admits states inside the region, the
safe controller can always recover the robot, whatever the AI did before.

The guard predicts the next state using the same physics model, so the check
is "after this command, will we still be inside?". If not, the command is
refused before it is applied.

**Verified:** the tests start the full *nonlinear* robot simulation from 2,000
random points on the edge of the region. The safe controller recovered every
one, and the robot never left the region (worst case: 99.8% of the limit).

> A technical note found along the way: the textbook formula for computing
> the LQR blew up numerically at 1 kHz. The code uses the numerically stable
> "Joseph form" instead (`src/core/safe_ctl.c`).

## 7. Safe model updates (the headline feature)

This is the commercial story: **shipping new AI models to machines without
betting the machine on them.**

When an operator loads a new model (`load <file>`):

1. **Validate before it runs.** The guard reads the file itself and checks its
   format, checksum (CRC-32) and that every weight is a finite number. A
   damaged file is refused and never reaches the AI.
2. **Hot-swap.** The guard tells the AI process to switch models while the
   robot keeps running. The robot does not stop.
3. **Probation (canary).** The new model runs on probation for 10,000 clean
   cycles (10 s). While on probation it gets a **tighter safety region**:
   its commands must keep the robot within 30% of the full recoverable region.
   Good models use under 20%; a subtly wrong one drifts past 30% long before
   it could get near the real edge.
4. **Rollback.** If anything fails during probation (unsafe output, missed
   deadline, crash), the guard immediately rolls back to the last good model.
   That model's answers are refused from then on, and the event is logged.
5. **Promotion.** If probation completes cleanly, the new model becomes the
   trusted model. If the AI process later crashes, it is restarted with this
   one.

A new model that is too slow to ever answer in time is rolled back on its
**first** missed deadline: the guard opens probation the moment it issues
the load, before seeing any answer.

### The demo models

Trained by `tools/train.py` (numpy only), each represents a realistic way an
update goes right or wrong:

| Model | Story | Outcome |
|---|---|---|
| `v1` | the model that ships first | runs, tracks the target (0.11 m error) |
| `v2` | an improved model | passes probation, promoted (0.066 m error) |
| `v3_nogyro` | a training bug dropped the tilt-rate sensor input | robot starts to oscillate, crosses the 30% probation limit, rolled back |
| `v4_heavy` | correct, but an ~800× bigger network | first answer misses the 400 µs deadline, rolled back |
| `corrupt` | damaged in transfer (one flipped bit) | refused at load: checksum mismatch |
| `tampered` | weights edited on purpose, CRC recomputed, v2's signature attached | refused at load: bad signature (guard started with `-K`) |

## 8. Supervision

- The guard **starts the AI process itself**.
- If the AI **dies**, the guard knows within the same cycle (its connection
  closes) and the safe controller takes over. A low-priority supervisor thread
  restarts the AI with the last trusted model. Repeated crashes back off,
  doubling the wait up to 2 s.
- If the AI **hangs** (stays alive but stops answering), the guard counts
  consecutive missed deadlines. After 100 (0.1 s) it kills the process, which
  is then restarted.

## 9. Why QNX

Published Simplex systems usually isolate the AI and the guard with a
**hypervisor**: two virtual machines. QNX is a **microkernel**: drivers,
file systems and services are all separate, isolated processes that
communicate by passing messages. So isolation is native, and Backstop uses
that directly:

| Need | QNX feature used |
|---|---|
| Isolate the AI from the guard | separate processes; the AI cannot touch the robot's channel |
| Know instantly when the AI dies | the kernel notifies the guard when the AI's connection closes |
| A strict 1 kHz clock | periodic timer delivering a **pulse** (a tiny kernel message) |
| A hard per-cycle deadline | a second, one-shot timer pulse |
| The "send action / get state" handshake | a blocking message (`devctl`) whose reply is held until the next tick |
| A standard interface anyone can use | a **resource manager**: the guard appears as files under `/dev/backstop/` |
| Low-priority clients must not slow the guard | fixed-priority channel (`_NTO_CHF_FIXED_PRIORITY`) and a separate management thread the real-time thread never waits on |
| Only the guard may command the robot | a QNX security policy: the AI's type can only answer the guard; it can't connect to the robot, open the operator files or create paths ([security.md](security.md)) |

### The `/dev/backstop/` interface

| Path | Use |
|---|---|
| `/dev/backstop/doer` | the AI connects here; one client at a time |
| `/dev/backstop/stats` | readable text: mode, counters, model state, timing histograms |
| `/dev/backstop/events` | readable log of every mode switch, model event, kill and note |
| `/dev/backstop/ctl` | writable commands (below) |

```
deadline <us>                 set the AI response budget
force safe | force auto       pin SAFE mode / release it
fault crash|hang|nan|slow [n] inject a fault into the AI (n ticks)
push <rad/s>                  shove the robot
load <path.bsnn>              hot-swap the model (probation + rollback)
reset                         put the robot upright at the origin
```

From a QNX shell, `cat /dev/backstop/stats` and
`echo "fault crash" > /dev/backstop/ctl` just work. No special client
library is needed.

### Timing we will measure on QNX

- **Cycle jitter:** how far the actual tick spacing strays from 1 ms.
- **AI response time:** from the state reply to the AI's answer.
- **Takeover time:** from a fault to the first safe command reaching the
  robot. By design this is at most one cycle (1 ms).

These are only meaningful on a real-time OS, so the dashboard shows them as
"measured on QNX only" when running the PC simulation.

## 10. The pieces

```
                 /dev/backstop/doer (one message per cycle)
   doer  ───────────────────────────────────────────►  backstopd  ──message──►  plantd
 (AI, MLP)  ◄──── state + commands ──────────────────  (guard, 1 kHz)  ◄─ state ─ (robot sim)
                                                         │
               /dev/backstop/stats  events  ctl  ◄───────┘
                              ▲
                              │  reads/writes like any client
                           bs_web  ──HTTP──►  browser dashboard
```

| Program | Role | File |
|---|---|---|
| `backstopd` | the guard; the only process allowed to command the robot | `src/guard/backstopd.c` |
| `doer` | the untrusted AI process; runs the neural network | `src/doer/doer.c` |
| `plantd` | the simulated robot | `src/plant/plantd.c` |
| `bs_web` | dashboard web server | `src/web/bs_web.c` |
| `bs_sim` | runs the whole system on a PC, no QNX needed | `tools/bs_sim.c` |

All the logic that decides what reaches the motors (physics, safe
controller, envelope, checks, hysteresis, model lifecycle, neural network)
lives in **portable C** in `src/core/`. It has no operating-system code, so
it is tested on a PC, and the QNX programs are thin shells around it.

## 11. The dashboard

Run `make web` and open http://localhost:8080/ (or run `bs_web` on the QNX
target).

- **Top row:** who is in control (AI or SAFE) and why, progress toward
  earning control back, model status (stable or on probation) with a progress
  bar, loop timing.
- **Robot view:** an animated robot on its track; green when the AI drives,
  orange when the safe controller does; the target marker; an arrow for the
  motor force; a gauge of how much of the safety envelope is in use.
- **Last 20 seconds:** tilt with the envelope's tilt limits, position against
  the target, and a coloured strip showing who was in control when.
- **Why the guard stepped in:** counts per reason, plus rollbacks and
  promotions.
- **Histograms:** AI response time (with the deadline marked), cycle
  interval, takeover time.
- **Controls:** crash, hang, NaN burst, slow burst, load any model, push left
  or right, force safe, release, reset, deadline slider.
- **Event log:** plain English, for example "model 6b4e1ade rolled back
  (DEADLINE), restored bce2e05c".

## 12. Where the idea goes

Nothing in the guard is specific to a balancing robot. Swap in a different
physics model and safe controller, and the same service protects:

- **Warehouse and delivery robots:** push new navigation models to a fleet
  over the air; a bad one rolls itself back instead of causing a recall.
- **Cars:** AI-based lane keeping or driving with a certified fallback. QNX
  already runs in hundreds of millions of vehicles, so the guard sits next to
  software that is already there.
- **Medical devices:** an AI-tuned insulin pump, ventilator or surgical
  robot, with a conventional, well-understood algorithm as the guaranteed
  fallback. This is the "Medical" half of our hackathon category.
- **Drones and industrial arms:** the same timing, range and recoverability
  checks apply.

### The commercial argument

Today, changing the AI on a safety-critical machine means re-certifying it,
because nobody can promise the new network is safe. With a Backstop-style
guard, **the safety argument rests on the guard and the safe controller**:
small, simple, verifiable code that rarely changes. The network can then be
updated often, because it is never trusted in the first place.

> **Ship AI updates to machines without betting the machine on them.**

## 13. Honest limits

Worth stating in the submission:

- **The guarantee is only as good as the model.** The recoverable region is
  computed from the physics equations; if the real machine differs (mass,
  friction, sensor noise), the margin must absorb it. The region uses 90% of
  the motor's force for that reason.
- **The safe controller only keeps the machine safe.** It does not do the
  AI's job: while it is in charge, the robot returns to the middle of the
  track and stands still instead of
  following the target.
- **Outside disturbances can't be prevented.** A hard enough push can knock
  the robot outside the safe region. The guard can only hand control to the
  safe controller immediately, which then recovers if physically possible.
- **The PC simulation is not real-time.** Timing numbers that matter come
  from the QNX build, and ours come from QNX in a nested VM. Worst-case
  timing on real hardware is still to be measured.
- **The guard is trusted code.** It must be simple and correct; that is why
  its decision logic is separated and tested.

## 14. How this maps to the judging criteria

| Criterion | How Backstop answers it |
|---|---|
| Technological implementation | C services built on QNX-native APIs (resource manager, pulses, timers, message passing), with a measured fault campaign |
| Design | one-command build and launch, dashboard, command-line control, documentation |
| Potential impact | safe AI updates for robots, vehicles and medical devices; takeover time is a hard real-time deadline |
| Innovation and AI creativity | the AI treated as untrusted; microkernel isolation instead of a hypervisor; recoverable region derived from physics |

Prizes targeted: Grand Prize; Best of Robotics & Medical; Best use of
QNX-specific Technologies; Best Codelab / Tutorial (a tutorial reusing this
code).

## 15. Status (14 November 2026)

**Running and verified on QNX 8.0** (QEMU x86_64, see
[qnx-results.md](qnx-results.md)):

- `backstopd`, `doer`, `plantd` and `bs_web` build with `qcc` from SDP
  8.0 with no warnings, and run on the target.
- Every fault, injected on the target: crash, hang, kill while blocked, NaN,
  slow answers, push, and the broken, corrupt, too-slow and good model
  updates. All behave as designed, and the robot stayed upright.
- Timing measured on the target: AI answer time mean 6.7 µs (max 243 µs) and
  a 98.8% share of control in a quiet run. The cycle-time spread comes from
  nested virtualization (QNX in QEMU in WSL2) and is documented.
- The dashboard is served from QNX; the guided demo runs end to end against it.
- One-command VM build (`scripts/qemu-image.sh`, no root needed) and deploy
  (`scripts/deploy.sh`).
- A QNX security policy, enforced on the target: a process with the AI's type
  is denied every attempt to bypass the guard (0 of 5), and even the root
  shell can't drive the robot ([security.md](security.md)).

**Verified on a PC:**

- 501 automated checks, including the end-to-end story.
- Fault campaign: 9 scenarios × 100 trials, clean and with system jitter.
  Every bad update is rejected, every good one promoted, and the robot never
  fell ([fault-campaign-host.md](fault-campaign-host.md)).

**Changed because of what QNX showed:** the guard merges catch-up timer
ticks; a model on probation gets a tighter envelope (30%) and a 10 s
probation; and an isolated system-caused deadline miss no longer rolls back
a good model.

**Still to do:**

- the under-3-minute demo video (shot list in [VIDEO.md](VIDEO.md))
- the public repository and submission text
- optional: a run on real hardware (Raspberry Pi 4 with `make qnx ARCH=aarch64le`)
## 16. Glossary

| Term | Meaning |
|---|---|
| **Simplex** | safety architecture: untrusted controller + trusted controller + guard |
| **Doer** | our name for the AI process |
| **Plant** | control-engineering term for the machine being controlled (here, the robot simulation) |
| **LQR** | linear quadratic regulator; a classical, provably stable controller |
| **Envelope / recoverable region** | set of robot states from which the safe controller is guaranteed to recover |
| **Hysteresis** | requiring 200 clean cycles before returning control, to prevent flapping |
| **Canary / probation** | running a new model under watch before trusting it |
| **Rollback** | reverting to the last trusted model |
| **Pulse** | a tiny, non-blocking QNX kernel message, used here for timer ticks |
| **Resource manager** | a QNX process that serves a path in the file system (here `/dev/backstop/`) |
| **QEMU** | the virtual machine we run QNX in |
| **SDP** | QNX Software Development Platform: the compiler and tools |
