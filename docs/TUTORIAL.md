# Codelab: put a hard deadline on an untrusted process with QNX message passing

**What you'll build:** a supervisor that gives an untrusted process (an AI
model, a plugin, third-party code) one job per millisecond. It then decides,
every cycle and within a bounded time, whether to use the answer or a safe
fallback. The same pattern is the core of [Backstop](../README.md), shown running
in the [demo video](https://youtu.be/ucOkcK7ffww).

**What you'll learn:**

- how a resource manager can *hold* a client's reply, so the reply becomes
  the "start working" signal;
- how to drive a control loop from **timer pulses** and enforce a per-cycle
  deadline;
- how QNX gives you **liveness detection for free** when a process dies;
- how to handle a client that hangs or is killed while blocked on you;
- how to keep the real-time thread from ever blocking on management work;
- how to confine the untrusted process with a QNX security policy.

**You need:** QNX SDP 8.0 and a QNX 8.0 target (the QEMU image from
`mkqnximage` is enough), plus this repository.

**Time:** about 45 minutes.

> All code below is taken from `src/guard/backstopd.c` and `src/doer/doer.c`,
> trimmed for reading. The decision logic is portable C in `src/core/` and is
> unit-tested on any Linux host with `make test`.

---

## 1. The pattern

```
 untrusted "doer"                     guard (1 kHz)                      actuator
 ───────────────                     ─────────────                      ────────
 devctl(STEP, answer k-1)  ───────►  receive; check answer
        (blocked)                    tick: send decision ──────────────►  plant
                           ◄───────  MsgReply(state k)   ◄──────────────  state
 compute answer k                    arm deadline (400 µs)
 devctl(STEP, answer k)    ───────►  answer before deadline? use it
                                     deadline pulse first? use fallback
```

Three ideas carry the design:

1. **The doer is always blocked on the guard.** It sends its answer and
   stays send-blocked until the guard replies with the next input. It can
   never run ahead or flood the guard, and it never needs a clock.
2. **The reply is the start signal.** The guard replies at a moment it
   chooses and records `ClockCycles()` at that instant. Latency is measured
   from there. The doer can't lie about it, because it never reports its own
   timing.
3. **Every cycle closes exactly once.** It closes when the answer arrives,
   when the deadline pulse fires, or when the connection drops, whichever
   comes first. After that, anything else for that cycle is stale and is
   discarded.

## 2. One channel, real-time priority, the right flags

The guard owns a single channel for its real-time work:

```c
int chid = ChannelCreate(_NTO_CHF_DISCONNECT | _NTO_CHF_UNBLOCK |
                         _NTO_CHF_FIXED_PRIORITY);
dispatch_t *dpp_rt = dispatch_create_channel(chid, DISPATCH_FLAG_NOLOCK);
```

- `_NTO_CHF_UNBLOCK`: if a blocked client is signalled or killed, the kernel
  tells us with a pulse instead of silently unblocking it (step 6).
- `_NTO_CHF_FIXED_PRIORITY`: the receiving thread keeps its own real-time
  priority. Without it, the thread would inherit the priority of whoever
  sent the message, and an untrusted client could lower the priority of the
  guard's loop.
- `_NTO_CHF_DISCONNECT`: we hear about connections going away.

Management traffic (stats, operator commands) goes to a **second** dispatch
handled by a lower-priority thread, so a slow `cat /dev/backstop/stats` can
never delay a control cycle.

## 3. Hold the reply

The doer opens `/dev/backstop/doer` and loops on one `devctl`:

```c
st.tick = BS_TICK_HELLO;                       /* first call: just "I'm here" */
for (;;) {
    int rc = devctl(fd, DCMD_BACKSTOP_STEP, &st, sizeof st, NULL);
    if (rc != EOK) return 1;
    /* st now holds state k (and maybe a command) */
    double f[BS_MLP_IN];
    bs_policy_features(st.s, st.state_tick, f);
    st.u    = bs_mlp_eval(&model, f);
    st.tick = st.state_tick;                   /* answer is for tick k */
}
```

On the guard side, `io_devctl` takes the answer and then **does not
reply**. It stores the receive ID and returns `_RESMGR_NOREPLY`:

```c
static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    ...
    uint64_t now = ClockCycles();
    const bs_step_t *st = _DEVCTL_DATA(msg->i);

    if (st->tick != BS_TICK_HELLO) {
        if (rt.cycle_open && !rt.decided && rt.replied && st->tick == rt.tick) {
            double lat = cc_to_us(now - rt.t_reply_cc);
            rt.prop.alive   = 1;
            rt.prop.on_time = lat <= (double)rt.deadline_us;
            rt.prop.u       = st->u;
            decide(now);                       /* closes the cycle */
        } else {
            rt.late_discarded++;               /* answer to an old tick */
        }
    }
    rt.pending_rcvid = ctp->rcvid;             /* hold it */
    return _RESMGR_NOREPLY;
}
```

The `st->tick == rt.tick` check matters. A late answer to tick *k-1* that
arrives during tick *k* is counted and thrown away. It can never be mistaken
for a fresh answer.

## 4. Drive the loop from timer pulses

Two timers deliver pulses to our own channel: a periodic 1 ms tick and a
one-shot deadline.

```c
rt.self_coid     = message_connect(dpp_rt, MSG_FLAG_SIDE_CHANNEL);
rt.code_tick     = pulse_attach(dpp_rt, MSG_FLAG_ALLOC_PULSE, 0, on_tick, NULL);
rt.code_deadline = pulse_attach(dpp_rt, MSG_FLAG_ALLOC_PULSE, 0, on_deadline, NULL);

struct sigevent ev_tick, ev_dl;
SIGEV_PULSE_INIT(&ev_tick, rt.self_coid, rt_prio, rt.code_tick, 0);
SIGEV_PULSE_INIT(&ev_dl,   rt.self_coid, rt_prio, rt.code_deadline, 0);
timer_create(CLOCK_MONOTONIC, &ev_tick, &rt.tick_tid);
timer_create(CLOCK_MONOTONIC, &ev_dl,   &rt.dl_tid);
```

Each tick does the whole cycle in order:

```c
static int on_tick(message_context_t *ctp, int code, unsigned flags, void *h)
{
    if (rt.cycle_open && !rt.decided) {        /* deadline pulse lost? */
        rt.prop.on_time = 0;                   /* close as a miss */
        decide(ClockCycles());
    }
    /* 1. last decision -> plant, new state back */
    MsgSend(rt.plant_coid, &m, sizeof m, &r, sizeof r);
    rt.tick++;
    /* 2. open the cycle and start the doer */
    rt.cycle_open = 1; rt.decided = 0;
    rt.prop.alive = rt.doer_open;
    if (rt.doer_open && rt.pending_rcvid != -1) reply_state();   /* MsgReply */
    /* 3. start the clock on it */
    if (!rt.doer_open) decide(ClockCycles());  /* nobody there: fail now */
    else               arm_deadline(rt.deadline_us);
    return 0;
}
```

The deadline handler only acts if the cycle is still open:

```c
static int on_deadline(message_context_t *ctp, int code, unsigned flags, void *h)
{
    if (!rt.cycle_open || rt.decided) return 0;            /* stale pulse */
    if (rt.replied && cc_to_us(ClockCycles() - rt.t_reply_cc) < 0.9 * rt.deadline_us)
        return 0;                                          /* armed last cycle */
    rt.prop.on_time = 0;
    decide(ClockCycles());
    return 0;
}
```

**Timer resolution.** On QNX 8.0, timers are high resolution out of the
box: a 400 µs one-shot needs no tuning. (`ClockPeriod()` changes are
rejected as "Not supported". Older QNX releases needed a finer clock tick
for this, which is what backstopd's `-c` option is for.)

**Catch-up ticks.** If the guard's thread is held up past a tick, the kernel
delivers the missed periods back to back. On QEMU we measured ticks 9 µs
apart. A new cycle started that quickly would judge the AI before it could
possibly answer, so `on_tick` merges any tick that arrives within half a
period of the previous one:

```c
if (rt.t_last_tick_cc && cc_to_us(now - rt.t_last_tick_cc) < 0.5 * BS_DT * 1e6) {
    rt.ticks_coalesced++;          /* reported in /dev/backstop/stats */
    return 0;
}
```

## 5. Liveness for free

When a process exits, crashes or is killed, the kernel closes its
connections. For a resource manager, that means `io_close_ocb` runs, so the
guard learns about the death in the same cycle without a heartbeat:

```c
static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    if (ocb->hdr.attr == &attr_doer) {
        rt.doer_open = 0;
        rt.pending_rcvid = -1;
        if (rt.cycle_open && !rt.decided) {
            rt.prop.alive = 0;
            decide(ClockCycles());             /* DEAD -> fallback, this cycle */
        }
    }
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}
```

A supervisor thread restarts the doer with `posix_spawn()` and backs off
exponentially if it keeps dying.

## 6. A client that hangs, or is killed while blocked

A hung doer stops calling `devctl`. Each tick, the deadline fires and the
fallback is used, so nothing unsafe happens. After 100 consecutive misses,
the guard sends the doer `SIGKILL`.

There is a catch. A process that is **reply-blocked** on a channel created
with `_NTO_CHF_UNBLOCK` can't be unblocked by a signal until the server
agrees. So the guard handles the unblock pulse and releases the client:

```c
static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
    if (rt.pending_rcvid != -1 && ctp->rcvid == rt.pending_rcvid) {
        MsgError(rt.pending_rcvid, EINTR);
        rt.pending_rcvid = -1;
        return _RESMGR_NOREPLY;
    }
    return iofunc_unblock_default(ctp, msg, ocb);
}
```

In Backstop the next tick replies within 1 ms anyway, so a killed doer can
only be held for one cycle. In a server that holds replies longer (waiting
for input, say), leaving this handler out leaves a killed client stuck until
that reply comes.

## 7. Never block the real-time thread

Operator commands (`echo "fault crash" > /dev/backstop/ctl`) arrive on the
management thread. They are parsed there and placed in a small queue. The
RT thread drains that queue with **`pthread_mutex_trylock`** only. If the
lock is busy, the commands wait for the next millisecond:

```c
static void drain_queue(void)
{
    if (pthread_mutex_trylock(&shared_mtx) != EOK) return;
    /* ... apply queued commands ... */
    pthread_mutex_unlock(&shared_mtx);
}
```

Statistics flow the other way. Every 10 ticks, the RT thread copies a
snapshot under the same trylock, and the management thread formats it for
`cat /dev/backstop/stats`.

## 8. Keep the decision portable

Everything above is plumbing. The actual judgement lives in
`bs_guard_decide()` in `src/core/guard_core.c`, which has no QNX
dependencies: is the answer alive, on time, finite, within actuator limits,
and does it keep the robot inside the recoverable envelope? That's why the
same logic runs in the browser demo (`make web`), in a 400-trial fault
campaign (`make campaign`) and in 501 unit tests, all on a laptop.

## 9. Run it

```sh
# host
source ~/qnxsdp/qnxsdp-env.sh
make qnx
scripts/qemu-image.sh                 # boots the QNX 8.0 VM
scripts/deploy.sh                     # copies + starts plantd, backstopd, bs_web

# target
cat /dev/backstop/stats
echo "fault hang"  > /dev/backstop/ctl
echo "fault crash" > /dev/backstop/ctl
echo "load /data/backstop/models/v3_nogyro.bsnn" > /dev/backstop/ctl
cat /dev/backstop/events
```

Open `http://localhost:8080/` (QEMU forwards the port) and press **Guided demo**.

What to look for in `/dev/backstop/stats`:

- `takeover_us`: time from the fault to the fallback reaching the actuator;
- `cycle_interval_us`: jitter of the 1 kHz loop;
- `ai_latency_us`: how long the doer took, measured by the guard.

## 10. Lock it down with a security policy

The guard can only judge commands the AI *sends it*. To stop a compromised
AI from going around the guard, give every process a security type and let
the kernel enforce what each type may do.

Start the AI with its own type, derived from the guard's:

```c
posix_spawnattr_t sa;
posix_spawnattr_init(&sa);
secpol_posix_spawnattr_settypeid(NULL, &sa, "doer", 0);   /* no-op without a policy */
posix_spawn(&pid, doer_bin, NULL, &sa, argv, environ);
```

and allow it exactly one thing:

```
derive_type backstopd_t doer doer_t;
allow backstopd_t self:ability { channel_connect:plantd_t settypeid:doer_t };
allow doer_t      self:ability { channel_connect:backstopd_t };
class backstop { doer observe operate };
allow doer_t backstopd_t:backstop doer;     /* checked in io_open() */
```

```sh
scripts/qemu-image.sh --secure && scripts/deploy.sh
on -T doer_t /data/backstop/bin/bs_attack   # 0 of 5 attempts allowed
```

The policy was built with QNX's own workflow: `--open` records what each
process really uses (`secpolgenerate`), then `--secure` enforces it. The
details, and an approach that didn't work, are in [security.md](security.md).

## 11. Exercises

1. Lower the deadline to 50 µs (`echo "deadline 50" > /dev/backstop/ctl`)
   and watch the `DEADLINE` count climb while the robot stays up.
2. Run `hogs` or a CPU-burner at a priority above the doer's but below the
   guard's. The guard's `cycle_interval_us` shouldn't move; the doer's
   latency will.
3. Replace the MLP in `doer.c` with your own policy. The guard needs no
   changes.
4. Move `plantd` to a real motor driver. Its interface is one `MsgSend`
   per tick.
