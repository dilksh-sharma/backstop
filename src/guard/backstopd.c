/*
 * backstopd - the guard. The only process allowed to command the plant.
 *
 *   backstopd -m models/v1.bsnn [-D doer-binary] [-d deadline_us]
 *             [-P rt_prio] [-c clock_period_us] [-v]
 *
 * Threads
 *   RT    (prio 60)  owns the 1 kHz cycle. Its channel serves the tick and
 *                    deadline pulses and /dev/backstop/doer. The channel has
 *                    _NTO_CHF_FIXED_PRIORITY so a low-priority client cannot
 *                    drag the guard's priority down.
 *   mgmt  (prio 10)  separate channel: /dev/backstop/{stats,events,ctl}.
 *                    Talks to RT through a mutex the RT thread only ever
 *                    *tries* to take, so RT never blocks on it.
 *   super (prio 10)  spawns the doer, waits for it to die, restarts it with
 *                    the last promoted (stable) model.
 *
 * One cycle (RT thread), driven by the periodic tick pulse:
 *   1. send the previous decision to the plant, get state s_k back
 *   2. reply to the doer's held devctl with s_k: this starts its compute
 *   3. arm the one-shot deadline timer
 *   4. first of: the doer's action for tick k, or the deadline pulse
 *   5. guard_core checks it and picks a_k (AI or safe)
 *   6. record outcome; a_k reaches the plant at step 1 of the next tick
 *
 * SPDX-License-Identifier: Apache-2.0
 */
struct bs_ocb;                      /* declared at file scope before iofunc.h uses it */
#define IOFUNC_OCB_T struct bs_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <sys/wait.h>
#include <secpol/secpol.h>

#include "backstop/guard_core.h"
#include "backstop/mlp.h"
#include "backstop/plant_model.h"
#include "backstop/proto.h"
#include "backstop/report.h"
#include "backstop/safe_ctl.h"
#include "backstop/signing.h"

extern char **environ;

struct bs_ocb {
    iofunc_ocb_t hdr;
    char        *buf;
    size_t       len;
};

/* ------------------------------------------------------------------ */
/* configuration                                                       */

static struct {
    unsigned    deadline_us;
    int         rt_prio, doer_prio, mgmt_prio;
    unsigned    clock_us;
    const char *doer_bin;
    char        model[BS_MODEL_PATH_MAX];
    int         verbose;
    const char *pubkey;
} cfg = {
    .deadline_us = 400, .rt_prio = 60, .doer_prio = 40, .mgmt_prio = 10,
    .clock_us = 0, .doer_bin = "/opt/backstop/bin/doer",
};

static void logf_(const char *fmt, ...)
{
    if (!cfg.verbose) return;
    va_list ap;
    va_start(ap, fmt);
    fputs("backstopd: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static uint64_t cps;                    /* ClockCycles per second */
static inline double cc_to_us(uint64_t dc) { return (double)dc * 1e6 / (double)cps; }

/* ------------------------------------------------------------------ */
/* control queue: mgmt + supervisor -> RT                              */

typedef enum { Q_CTL, Q_DOER_SPAWNED, Q_DOER_EXITED, Q_NOTE } qkind_t;

typedef struct {
    qkind_t  kind;
    bs_ctl_t ctl;               /* Q_CTL */
    uint32_t status;            /* Q_DOER_EXITED */
    char     text[48];          /* Q_NOTE */
} qitem_t;

#define QLEN 32

/* Everything below is protected by shared_mtx. RT uses trylock only. */
static pthread_mutex_t shared_mtx = PTHREAD_MUTEX_INITIALIZER;
static qitem_t  q[QLEN];
static unsigned q_head, q_tail;          /* head: next to pop */
static bs_snapshot_t snap;

static int q_push(const qitem_t *it)
{
    pthread_mutex_lock(&shared_mtx);
    int ok = (q_tail - q_head) < QLEN;
    if (ok) q[q_tail++ % QLEN] = *it;
    pthread_mutex_unlock(&shared_mtx);
    return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* RT-owned state                                                      */

static atomic_int doer_pid = -1;

static struct {
    bs_safe_t  safe;
    bs_guard_t g;
    dispatch_t *dpp;
    int        plant_coid, self_coid;
    timer_t    tick_tid, dl_tid;
    int        code_tick, code_deadline;
    unsigned   deadline_us;

    uint64_t   tick;
    double     s[BS_NX];
    double     a_next;
    double     push_pending;
    int        reset_pending;

    int        doer_open;
    int        pending_rcvid;           /* doer blocked for its next state */
    int        cycle_open, decided, replied;
    uint64_t   t_reply_cc, t_last_tick_cc;
    bs_proposal_t prop;

    /* command piggybacked on the next reply to the doer */
    bs_step_t  cmd;
    int        cmd_pending;

    int        takeover_pending;
    uint64_t   t_fault_cc;
    bs_hist_t  interval_us, takeover_us;
    uint64_t   late_discarded;
    uint64_t   ticks_coalesced;
    double     peak_frac, peak_th, peak_x;      /* worst robot state since reset */
    uint64_t   doer_spawns;
    uint32_t   plant_episodes_seen;     /* driver fallback episodes already logged */
    int        plant_seen;              /* had a reply from the plant this run */

    char       stable_path[BS_MODEL_PATH_MAX];
    char       candidate_path[BS_MODEL_PATH_MAX];
} rt;

static iofunc_attr_t attr_doer, attr_stats, attr_events, attr_ctl;

/* ------------------------------------------------------------------ */
/* RT: decisions                                                       */

static void arm_deadline(unsigned us)
{
    struct itimerspec its = { 0 };
    its.it_value.tv_sec  = us / 1000000u;
    its.it_value.tv_nsec = (long)(us % 1000000u) * 1000L;
    int flags = 0;
#ifdef TIMER_PRECISE
    flags |= TIMER_PRECISE;     /* ignore timer tolerance (QNX 7.1+) */
#endif
    timer_settime(rt.dl_tid, flags, &its, NULL);
}

static void disarm_deadline(void)
{
    struct itimerspec its = { 0 };
    timer_settime(rt.dl_tid, 0, &its, NULL);
}

static void decide(uint64_t now_cc)
{
    bs_mode_t before = rt.g.mode;
    bs_decision_t d = bs_guard_decide(&rt.g, rt.tick, rt.s, &rt.prop);
    rt.a_next = d.u;
    rt.decided = 1;
    disarm_deadline();

    if (before == BS_MODE_AI && d.mode == BS_MODE_SAFE && d.reason != BS_R_FORCED) {
        /* fault onset: for a deadline miss, when the budget ran out */
        rt.t_fault_cc = (d.reason == BS_R_DEADLINE)
            ? rt.t_reply_cc + (uint64_t)((double)rt.deadline_us * 1e-6 * (double)cps)
            : now_cc;
        if (rt.t_fault_cc > now_cc) rt.t_fault_cc = now_cc;
        rt.takeover_pending = 1;
    }

    if (d.actions & BS_ACT_ROLLBACK) {
        memset(&rt.cmd, 0, sizeof rt.cmd);
        rt.cmd.cmd = BS_CMD_ROLLBACK;
        rt.cmd_pending = 1;
        logf_("rollback to %s", rt.stable_path);
        rt.candidate_path[0] = '\0';
    }
    if (d.actions & BS_ACT_PROMOTE) {
        memcpy(rt.stable_path, rt.candidate_path, sizeof rt.stable_path);
        rt.candidate_path[0] = '\0';
        logf_("promoted %s", rt.stable_path);
    }
    if (d.actions & BS_ACT_KILL) {
        pid_t pid = atomic_load(&doer_pid);
        if (pid > 0) kill(pid, SIGKILL);
        logf_("doer hung, killed pid %d", (int)pid);
    }
}

static void reply_state(void)
{
    struct {
        struct _io_devctl_reply hdr;
        bs_step_t         st;
    } r;
    memset(&r, 0, sizeof r);
    r.hdr.ret_val = 0;
    r.hdr.nbytes  = sizeof r.st;
    if (rt.cmd_pending) {
        r.st = rt.cmd;
        rt.cmd_pending = 0;
    }
    r.st.state_tick = rt.tick;
    memcpy(r.st.s, rt.s, sizeof r.st.s);

    int rcvid = rt.pending_rcvid;
    rt.pending_rcvid = -1;
    rt.t_reply_cc = ClockCycles();
    if (MsgReply(rcvid, EOK, &r, sizeof r) == -1) {
        /* the doer vanished between messages; liveness handles it */
        rt.replied = 0;
        return;
    }
    rt.replied = 1;
}

/* Pull operator / supervisor commands without ever blocking. */
static void drain_queue(void)
{
    if (pthread_mutex_trylock(&shared_mtx) != EOK) return;
    while (q_head != q_tail) {
        qitem_t *it = &q[q_head % QLEN];
        const bs_ctl_t *c = &it->ctl;
        if (it->kind == Q_CTL && rt.cmd_pending &&
            (c->kind == BS_CTL_LOAD || c->kind == BS_CTL_FAULT))
            break;                      /* one doer command per cycle */
        switch (it->kind) {
        case Q_CTL:
            switch (c->kind) {
            case BS_CTL_DEADLINE:
                rt.deadline_us = c->a;
                bs_guard_note(&rt.g, rt.tick, "deadline changed");
                break;
            case BS_CTL_FORCE:
                bs_guard_force_safe(&rt.g, c->a != 0, rt.tick);
                break;
            case BS_CTL_FAULT:
                memset(&rt.cmd, 0, sizeof rt.cmd);
                rt.cmd.cmd = BS_CMD_FAULT;
                rt.cmd.arg = c->a;
                rt.cmd.arg2 = c->b;
                rt.cmd_pending = 1;
                bs_guard_note(&rt.g, rt.tick, "fault injected");
                break;
            case BS_CTL_PUSH:
                rt.push_pending += c->val;
                bs_guard_note(&rt.g, rt.tick, "push");
                break;
            case BS_CTL_LOAD:
                memset(&rt.cmd, 0, sizeof rt.cmd);
                rt.cmd.cmd = BS_CMD_LOAD;
                memcpy(rt.cmd.path, c->path, sizeof rt.cmd.path);
                rt.cmd_pending = 1;
                memcpy(rt.candidate_path, c->path, sizeof rt.candidate_path);
                bs_guard_begin_canary(&rt.g, rt.tick, c->a);
                break;
            case BS_CTL_RESET:
                rt.reset_pending = 1;
                bs_guard_note(&rt.g, rt.tick, "plant reset");
                break;
            case BS_CTL_STATS_RESET:
                /* in the RT thread, so nothing reads a half-cleared histogram */
                bs_hist_init(&rt.interval_us, 900.0, 5.0);
                bs_hist_init(&rt.takeover_us, 0.0, 25.0);
                bs_hist_init(&rt.g.ai_latency_us, 0.0, 20.0);
                memset(rt.g.reason_count, 0, sizeof rt.g.reason_count);
                rt.g.ticks = rt.g.ai_ticks = rt.g.switches = 0;
                rt.late_discarded = rt.ticks_coalesced = 0;
                rt.peak_frac = rt.peak_th = rt.peak_x = 0.0;
                bs_guard_note(&rt.g, rt.tick, "stats reset");
                break;
            }
            break;
        case Q_DOER_SPAWNED:
            rt.doer_spawns++;
            bs_guard_doer_restarted(&rt.g, rt.tick);
            break;
        case Q_DOER_EXITED: {
            char note[48];
            snprintf(note, sizeof note, "doer exited (status 0x%x)", it->status);
            bs_guard_note(&rt.g, rt.tick, note);
            break;
        }
        case Q_NOTE:
            bs_guard_note(&rt.g, rt.tick, it->text);
            break;
        }
        q_head++;
    }
    pthread_mutex_unlock(&shared_mtx);
}

static void publish_snapshot(void)
{
    if (pthread_mutex_trylock(&shared_mtx) != EOK) return;
    snap.platform = "qnx";
    snap.g = rt.g;
    snap.tick = rt.tick;
    memcpy(snap.s, rt.s, sizeof snap.s);
    snap.u = rt.a_next;
    snap.deadline_us = rt.deadline_us;
    snap.interval_us = rt.interval_us;
    snap.takeover_us = rt.takeover_us;
    snap.late_discarded = rt.late_discarded;
    snap.ticks_coalesced = rt.ticks_coalesced;
    snap.peak_frac = rt.peak_frac;
    snap.peak_th = rt.peak_th;
    snap.peak_x = rt.peak_x;
    snap.doer_pid = atomic_load(&doer_pid);
    snap.doer_connected = rt.doer_open;
    snap.doer_spawns = rt.doer_spawns;
    memcpy(snap.stable_path, rt.stable_path, sizeof snap.stable_path);
    memcpy(snap.candidate_path, rt.candidate_path, sizeof snap.candidate_path);
    bs_snapshot_fill_safe(&snap, &rt.safe);
    pthread_mutex_unlock(&shared_mtx);
}

/* ------------------------------------------------------------------ */
/* RT: pulses                                                          */

static int on_tick(message_context_t *ctp, int code, unsigned flags, void *h)
{
    uint64_t now = ClockCycles();
    /* After a late timer expiry the kernel delivers the missed periods back
     * to back. Starting a cycle a few microseconds after the last one would
     * judge the AI before it could possibly answer, so merge any tick that
     * arrives within half a period of the previous one. */
    if (rt.t_last_tick_cc && cc_to_us(now - rt.t_last_tick_cc) < 0.5 * BS_DT * 1e6) {
        rt.ticks_coalesced++;
        return 0;
    }
    if (rt.t_last_tick_cc)
        bs_hist_add(&rt.interval_us, cc_to_us(now - rt.t_last_tick_cc));
    rt.t_last_tick_cc = now;

    /* A cycle can only still be open here if the deadline pulse was lost
     * or late; close it as a miss rather than reuse a stale proposal. */
    if (rt.cycle_open && !rt.decided) {
        rt.prop.on_time = 0;
        decide(now);
    }

    drain_queue();

    /* 1. previous decision -> plant, new state back */
    bs_plant_msg_t m = { 0 };
    bs_plant_reply_t r;
    m.type = rt.reset_pending ? BS_PLANT_MSG_RESET : BS_PLANT_MSG_STEP;
    m.u = rt.a_next;
    m.push_thd = rt.push_pending;
    if (MsgSend(rt.plant_coid, &m, sizeof m, &r, sizeof r) == 0) {
        memcpy(rt.s, r.s, sizeof rt.s);
        double fr = bs_safe_lyap(&rt.safe, rt.s) / rt.safe.c;
        if (fr > rt.peak_frac) rt.peak_frac = fr;
        if (fabs(rt.s[BS_ITH]) > rt.peak_th) rt.peak_th = fabs(rt.s[BS_ITH]);
        if (fabs(rt.s[BS_IX]) > rt.peak_x) rt.peak_x = fabs(rt.s[BS_IX]);
        rt.push_pending = 0.0;
        rt.reset_pending = 0;
        /* The plant's driver holds the robot whenever the guard goes silent
         * (this guard was down, or stalled). Record each such episode. */
        if (r.fallback_episodes > rt.plant_episodes_seen) {
            char note[48];
            snprintf(note, sizeof note, "%s: driver held robot %u ms",
                     rt.plant_seen ? "guard stalled" : "guard restarted",
                     (unsigned)r.last_episode_ms);
            bs_guard_note(&rt.g, rt.tick, note);
            logf_("%s", note);
        }
        rt.plant_episodes_seen = r.fallback_episodes;
        rt.plant_seen = 1;
    }
    uint64_t sent = ClockCycles();
    if (rt.takeover_pending) {
        bs_hist_add(&rt.takeover_us, cc_to_us(sent - rt.t_fault_cc));
        rt.takeover_pending = 0;
    }
    rt.tick++;

    /* 2-3. open the cycle */
    rt.cycle_open = 1;
    rt.decided = 0;
    rt.replied = 0;
    memset(&rt.prop, 0, sizeof rt.prop);
    rt.prop.alive = rt.doer_open;

    if (rt.doer_open && rt.pending_rcvid != -1) reply_state();

    if (!rt.doer_open) {
        decide(sent);                   /* liveness fails immediately */
    } else {
        arm_deadline(rt.deadline_us);
    }

    if (rt.tick % 10 == 0) publish_snapshot();
    return 0;
}

static int on_deadline(message_context_t *ctp, int code, unsigned flags, void *h)
{
    if (!rt.cycle_open || rt.decided) return 0;     /* stale pulse */
    uint64_t now = ClockCycles();
    /* Guard against a pulse armed in an earlier cycle. */
    if (rt.replied && cc_to_us(now - rt.t_reply_cc) < 0.9 * rt.deadline_us)
        return 0;
    rt.prop.on_time = 0;
    decide(now);
    return 0;
}

/* ------------------------------------------------------------------ */
/* resource manager handlers                                           */

static IOFUNC_OCB_T *ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *attr)
{
    return calloc(1, sizeof(struct bs_ocb));
}

static void ocb_free(IOFUNC_OCB_T *ocb)
{
    free(ocb->buf);
    free(ocb);
}

static iofunc_funcs_t ocb_funcs = { .nfuncs = _IOFUNC_NFUNCS, .ocb_calloc = ocb_calloc, .ocb_free = ocb_free };
static iofunc_mount_t mountpoint = { .funcs = &ocb_funcs };

/* Who may open what is decided by the security policy (custom class
 * "backstop", see policy/backstop.secpol): the AI gets "doer" only, the
 * dashboard and operator get "observe" and "operate". Without a policy,
 * libsecpol falls back to requiring a root client. */
static secpol_permission_t *perm_doer, *perm_observe, *perm_operate;
static uint32_t self_type;

static int permitted(resmgr_context_t *ctp, RESMGR_HANDLE_T *handle)
{
    secpol_permission_t *p = handle == &attr_doer ? perm_doer
                           : handle == &attr_ctl  ? perm_operate
                           : perm_observe;
    return p && secpol_check_permission(&ctp->info, self_type, p) == 0;
}

static int io_open(resmgr_context_t *ctp, io_open_t *msg,
                   RESMGR_HANDLE_T *handle, void *extra)
{
    if (!permitted(ctp, handle)) return EACCES;
    if (handle == &attr_doer) {
        if (rt.doer_open) return EBUSY;         /* one AI at a time */
        int status = iofunc_open_default(ctp, msg, handle, extra);
        if (status == EOK) {
            rt.doer_open = 1;
            rt.pending_rcvid = -1;
        }
        return status;
    }
    return iofunc_open_default(ctp, msg, handle, extra);
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    if (ocb->hdr.attr == &attr_doer) {
        /* Liveness: the doer's connection closed (exit, crash or kill). */
        rt.doer_open = 0;
        rt.pending_rcvid = -1;
        if (rt.cycle_open && !rt.decided) {
            rt.prop.alive = 0;
            decide(ClockCycles());
        }
    }
    return iofunc_close_ocb_default(ctp, reserved, &ocb->hdr);
}

/* A client blocked on us got a signal (e.g. SIGKILL from the supervisor).
 * Release it, or it cannot die: the channel has _NTO_CHF_UNBLOCK, so the
 * kernel waits for us. The resmgr layer puts the blocked client's rcvid in
 * ctp->rcvid. Verified on QNX 8.0: `slay -s KILL doer` while it is blocked here
 * is seen as DEAD in the same cycle. */
static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
    if (rt.pending_rcvid != -1 && ctp->rcvid == rt.pending_rcvid) {
        MsgError(rt.pending_rcvid, EINTR);
        rt.pending_rcvid = -1;
        return _RESMGR_NOREPLY;
    }
    return iofunc_unblock_default(ctp, msg, &ocb->hdr);
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, &ocb->hdr);
    if (status != _RESMGR_DEFAULT) return status;
    if (ocb->hdr.attr != &attr_doer || msg->i.dcmd != DCMD_BACKSTOP_STEP)
        return ENOSYS;
    if (msg->i.nbytes < sizeof(bs_step_t)) return EINVAL;

    uint64_t now = ClockCycles();
    const bs_step_t *st = _DEVCTL_DATA(msg->i);

    if (st->tick != BS_TICK_HELLO) {
        if (rt.cycle_open && !rt.decided && rt.replied && st->tick == rt.tick) {
            double lat = cc_to_us(now - rt.t_reply_cc);
            rt.prop.alive = 1;
            rt.prop.on_time = lat <= (double)rt.deadline_us;
            rt.prop.u = st->u;
            rt.prop.model_id = st->model_id;
            rt.prop.latency_us = lat;
            decide(now);
        } else {
            rt.late_discarded++;        /* answer to an old tick */
        }
        if (st->flags & BS_STEP_LOAD_FAILED)
            bs_guard_note(&rt.g, rt.tick, "doer failed to load model");
    }

    /* Hold the reply: the next state goes out on the next tick. */
    rt.pending_rcvid = ctp->rcvid;
    return _RESMGR_NOREPLY;
}

/* -- management paths (mgmt thread) -- */

static bs_snapshot_t view;  /* mgmt-thread copy */

static void take_view(void)
{
    pthread_mutex_lock(&shared_mtx);
    view = snap;
    pthread_mutex_unlock(&shared_mtx);
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, &ocb->hdr, NULL);
    if (status != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    iofunc_attr_t *a = ocb->hdr.attr;
    if (a == &attr_doer) return EBADF;

    if (ocb->hdr.offset == 0) {         /* fresh snapshot per read pass */
        const int cap = 48 * 1024;
        if (!ocb->buf && !(ocb->buf = malloc(cap))) return ENOMEM;
        if (a == &attr_ctl) {
            ocb->len = (size_t)snprintf(ocb->buf, cap, "%s", bs_ctl_help);
        } else {
            take_view();
            ocb->len = (a == &attr_stats) ? bs_report_stats(&view, ocb->buf, cap)
                                          : bs_report_events(&view, ocb->buf, cap);
        }
    }
    size_t off = (size_t)ocb->hdr.offset;
    size_t n = off < ocb->len ? ocb->len - off : 0;
    if (n > msg->i.nbytes) n = msg->i.nbytes;
    MsgReply(ctp->rcvid, (long)n, ocb->buf + off, n);
    ocb->hdr.offset += n;
    return _RESMGR_NOREPLY;
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_write_verify(ctp, msg, &ocb->hdr, NULL);
    if (status != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    if (ocb->hdr.attr != &attr_ctl) return EBADF;

    char buf[512];
    size_t n = msg->i.nbytes;
    if (n >= sizeof buf) return E2BIG;
    if (resmgr_msgread(ctp, buf, n, sizeof msg->i) != (ssize_t)n) return EIO;
    buf[n] = '\0';

    int rc = EOK;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        qitem_t it;
        char why[64] = "";
        memset(&it, 0, sizeof it);
        int pr = bs_ctl_parse(line, &it.ctl, why, sizeof why);
        if (pr == 1) continue;
        if (pr == 0) {
            it.kind = Q_CTL;
            if (q_push(&it) != 0) rc = EAGAIN;
        } else {
            /* refused: record why in the event log, fail the write */
            it.kind = Q_NOTE;
            snprintf(it.text, sizeof it.text, "ctl refused: %.34s", why);
            q_push(&it);
            rc = EINVAL;
        }
    }
    if (rc != EOK) return rc;
    _IO_SET_WRITE_NBYTES(ctp, n);
    return EOK;
}

/* ------------------------------------------------------------------ */
/* threads                                                             */

static void set_prio(int prio)
{
    struct sched_param sp = { .sched_priority = prio };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

static void *mgmt_thread(void *arg)
{
    dispatch_t *dpp = arg;
    set_prio(cfg.mgmt_prio);
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if (!(ctp = dispatch_block(ctp))) { perror("mgmt dispatch_block"); continue; }
        dispatch_handler(ctp);
    }
    return NULL;
}

static void *supervisor_thread(void *arg)
{
    set_prio(cfg.mgmt_prio);
    unsigned backoff_ms = 20;
    for (;;) {
        char model[BS_MODEL_PATH_MAX], prio[16];
        pthread_mutex_lock(&shared_mtx);
        memcpy(model, snap.stable_path, sizeof model);
        pthread_mutex_unlock(&shared_mtx);
        snprintf(prio, sizeof prio, "%d", cfg.doer_prio);

        char *argv[] = { (char *)cfg.doer_bin, "-m", model, "-p", prio, NULL };
        pid_t pid;
        /* Under a security policy the AI runs as its own, restricted type,
         * derived from ours ("derive_type backstopd_t doer doer_t;"). Without
         * a policy this is a no-op. */
        posix_spawnattr_t sa;
        posix_spawnattr_init(&sa);
        if (secpol_posix_spawnattr_settypeid(NULL, &sa, "doer", 0) == -1 && errno != ENOTSUP)
            logf_("no security type for doer (%s); spawning with ours", strerror(errno));
        int rc = posix_spawn(&pid, cfg.doer_bin, NULL, &sa, argv, environ);
        posix_spawnattr_destroy(&sa);
        if (rc != 0) {
            fprintf(stderr, "backstopd: spawn %s: %s\n", cfg.doer_bin, strerror(rc));
            sleep(1);
            continue;
        }
        atomic_store(&doer_pid, pid);
        qitem_t it = { .kind = Q_DOER_SPAWNED };
        q_push(&it);
        logf_("doer pid %d model %s", (int)pid, model);

        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int st = 0;
        while (waitpid(pid, &st, 0) == -1 && errno == EINTR) { }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        atomic_store(&doer_pid, -1);

        qitem_t ex = { .kind = Q_DOER_EXITED, .status = (uint32_t)st };
        q_push(&ex);

        /* crash loops back off; a doer that ran for a while restarts fast */
        double ran = (double)(t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
        backoff_ms = ran > 2.0 ? 20 : (backoff_ms * 2 > 2000 ? 2000 : backoff_ms * 2);
        usleep(backoff_ms * 1000);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* setup                                                               */

static int attach_path(dispatch_t *dpp, const char *path, iofunc_attr_t *attr,
                       mode_t mode, resmgr_connect_funcs_t *cf,
                       resmgr_io_funcs_t *io)
{
    resmgr_attr_t ra;
    memset(&ra, 0, sizeof ra);
    ra.nparts_max = 2;
    ra.msg_max_size = 2048;
    iofunc_attr_init(attr, S_IFCHR | mode, NULL, NULL);
    attr->mount = &mountpoint;
    int id = resmgr_attach(dpp, &ra, path, _FTYPE_ANY, 0, cf, io, attr);
    if (id == -1) { fprintf(stderr, "backstopd: attach %s: %s\n", path, strerror(errno)); return -1; }
    return 0;
}

static void usage(void)
{
    fprintf(stderr,
        "usage: backstopd -m model.bsnn [-D doer] [-d deadline_us] [-P rt_prio]\n"
        "                 [-c clock_period_us] [-K release.pub] [-v]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "m:D:d:P:c:K:v")) != -1) {
        switch (opt) {
        case 'm': snprintf(cfg.model, sizeof cfg.model, "%s", optarg); break;
        case 'D': cfg.doer_bin = optarg; break;
        case 'd': cfg.deadline_us = (unsigned)atoi(optarg); break;
        case 'P': cfg.rt_prio = atoi(optarg); break;
        case 'c': cfg.clock_us = (unsigned)atoi(optarg); break;
        case 'K': cfg.pubkey = optarg; break;
        case 'v': cfg.verbose = 1; break;
        default: usage();
        }
    }
    if (!cfg.model[0]) usage();
    cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;

    /* The guard validates the initial model too; it never launches an AI
     * it has not checked. */
    bs_mlp_t m0;
    char err[64];
    if (bs_mlp_load(&m0, cfg.model, err, sizeof err) != 0) {
        fprintf(stderr, "backstopd: %s: %s\n", cfg.model, err);
        return 1;
    }
    if (cfg.pubkey) {
        static uint8_t pk[32];
        if (bs_load_public_key(cfg.pubkey, pk) != 0) {
            fprintf(stderr, "backstopd: %s: not a 32-byte Ed25519 public key\n", cfg.pubkey);
            return 1;
        }
        if (bs_model_verify(cfg.model, pk, err, sizeof err) != 0) {
            fprintf(stderr, "backstopd: %s: %s\n", cfg.model, err);
            return 1;
        }
        bs_set_trusted_key(pk);
        fprintf(stderr, "backstopd: signed updates only (key %s)\n", cfg.pubkey);
    }

    if (bs_safe_init(&rt.safe, &BS_PLANT_DEFAULT, &BS_SAFE_DEFAULT) != 0) {
        fprintf(stderr, "backstopd: safe controller synthesis failed\n");
        return 1;
    }
    bs_guard_init(&rt.g, &BS_GUARD_DEFAULT, &rt.safe, m0.id);
    bs_mlp_free(&m0);
    rt.deadline_us = cfg.deadline_us;
    rt.pending_rcvid = -1;
    snprintf(rt.stable_path, sizeof rt.stable_path, "%s", cfg.model);
    bs_hist_init(&rt.interval_us, 900.0, 5.0);      /* 900..1100 us */
    bs_hist_init(&rt.takeover_us, 0.0, 25.0);        /* 0..1000 us */
    publish_snapshot();

    if (cfg.clock_us) {
        struct _clockperiod cp = { .nsec = cfg.clock_us * 1000u, .fract = 0 };
        if (ClockPeriod(CLOCK_REALTIME, &cp, NULL, 0) == -1)
            perror("backstopd: ClockPeriod (QNX 8 timers are already high resolution; -c ignored)");
    }

    /* plant */
    for (int i = 0; i < 50; i++) {
        rt.plant_coid = name_open(BS_PLANT_NAME, 0);
        if (rt.plant_coid != -1) break;
        usleep(100000);
    }
    if (rt.plant_coid == -1) { perror("backstopd: name_open plant"); return 1; }

    /* RT channel: fixed priority so clients cannot lower ours */
    int chid = ChannelCreate(_NTO_CHF_DISCONNECT | _NTO_CHF_UNBLOCK |
                             _NTO_CHF_FIXED_PRIORITY);
    if (chid == -1) { perror("backstopd: ChannelCreate"); return 1; }
    dispatch_t *dpp_rt = dispatch_create_channel(chid, DISPATCH_FLAG_NOLOCK);
    dispatch_t *dpp_mg = dispatch_create();
    if (!dpp_rt || !dpp_mg) { perror("backstopd: dispatch_create"); return 1; }
    rt.dpp = dpp_rt;

    self_type    = secpol_type_id();
    perm_doer    = secpol_get_permission(NULL, "backstop", "doer", 0);
    perm_observe = secpol_get_permission(NULL, "backstop", "observe", 0);
    perm_operate = secpol_get_permission(NULL, "backstop", "operate", 0);
    if (!perm_doer || !perm_observe || !perm_operate)
        logf_("security policy has no backstop class: opens will be refused");

    static resmgr_connect_funcs_t cf;
    static resmgr_io_funcs_t io;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &io);
    cf.open = io_open;
    io.close_ocb = io_close_ocb;
    io.unblock = io_unblock;
    io.devctl = io_devctl;
    io.read = io_read;
    io.write = io_write;

    if (attach_path(dpp_rt, BS_PATH_DOER,   &attr_doer,   0600, &cf, &io) ||
        attach_path(dpp_mg, BS_PATH_STATS,  &attr_stats,  0444, &cf, &io) ||
        attach_path(dpp_mg, BS_PATH_EVENTS, &attr_events, 0444, &cf, &io) ||
        attach_path(dpp_mg, BS_PATH_CTL,    &attr_ctl,    0620, &cf, &io))
        return 1;

    /* pulses and timers */
    rt.code_tick = pulse_attach(dpp_rt, MSG_FLAG_ALLOC_PULSE, 0, on_tick, NULL);
    rt.code_deadline = pulse_attach(dpp_rt, MSG_FLAG_ALLOC_PULSE, 0, on_deadline, NULL);
    rt.self_coid = message_connect(dpp_rt, MSG_FLAG_SIDE_CHANNEL);
    if (rt.code_tick == -1 || rt.code_deadline == -1 || rt.self_coid == -1) {
        perror("backstopd: pulse setup");
        return 1;
    }

    struct sigevent ev_tick, ev_dl;
    SIGEV_PULSE_INIT(&ev_tick, rt.self_coid, cfg.rt_prio, rt.code_tick, 0);
    SIGEV_PULSE_INIT(&ev_dl, rt.self_coid, cfg.rt_prio, rt.code_deadline, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev_tick, &rt.tick_tid) == -1 ||
        timer_create(CLOCK_MONOTONIC, &ev_dl, &rt.dl_tid) == -1) {
        perror("backstopd: timer_create");
        return 1;
    }

    pthread_attr_t ta;
    pthread_t th;
    pthread_attr_init(&ta);
    pthread_attr_setdetachstate(&ta, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &ta, mgmt_thread, dpp_mg);
    pthread_create(&th, &ta, supervisor_thread, NULL);

    set_prio(cfg.rt_prio);
    dispatch_context_t *ctp = dispatch_context_alloc(dpp_rt);

    struct itimerspec its = { { 0, 1000000 }, { 0, 1000000 } };
    int tflags = 0;
#ifdef TIMER_PRECISE
    tflags |= TIMER_PRECISE;
#endif
    timer_settime(rt.tick_tid, tflags, &its, NULL);
    logf_("running: deadline %u us, rt prio %d", rt.deadline_us, cfg.rt_prio);

    for (;;) {
        if (!(ctp = dispatch_block(ctp))) { perror("rt dispatch_block"); continue; }
        dispatch_handler(ctp);
    }
}
