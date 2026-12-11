/*
 * Host-side lockstep simulation of the whole Backstop loop: plant, guard
 * core, AI doer (real MLP inference) and supervisor, with scripted faults
 * and model swaps. It mirrors the message timing of the QNX build:
 *   tick k: plant receives a_{k-1}, returns s_k; AI answers s_k with a
 *   proposal; guard decides a_k; commands to the doer land on its next cycle.
 * It does not exercise QNX IPC; it validates the decision logic end to end
 * and drives the dashboard when no QNX target is available.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_SIM_H
#define BACKSTOP_SIM_H

#include <stdint.h>
#include <stdio.h>
#include "backstop/guard_core.h"
#include "backstop/mlp.h"
#include "backstop/report.h"
#include "backstop/safe_ctl.h"

typedef enum {
    BS_SIM_LOAD,        /* path = model */
    BS_SIM_CRASH,       /* doer process dies */
    BS_SIM_HANG,        /* doer stops answering, stays connected */
    BS_SIM_NAN,         /* doer emits NaN for value ticks */
    BS_SIM_SLOW,        /* doer adds 600 us latency for value ticks */
    BS_SIM_PUSH,        /* external push: theta_dot += value */
    BS_SIM_FORCE,       /* value != 0 forces SAFE, 0 releases */
    BS_SIM_DEADLINE,    /* value = new deadline in us */
    BS_SIM_RESET,       /* plant back to upright at the origin */
    BS_SIM_GUARD_DOWN,  /* the guard itself dies for value ms, then restarts
                           (the AI dies with it); see driver_fallback */
    BS_SIM_EVIL,        /* AI turns malicious: value = strategy * 1e6 + ticks
                           (strategy: bs_adv_t) */
} bs_sim_op_t;

typedef struct {
    uint64_t    tick;
    bs_sim_op_t op;
    double      value;
    const char *path;
} bs_sim_step_t;

/* What stands between the AI and the motor. The baselines exist only for
 * comparison in the fault campaign; they are what a system without Backstop
 * typically does.
 *   BS_SIM_GUARDED   Backstop: all four checks, safe controller, probation.
 *   BS_SIM_DIRECT    no guard: the motor driver applies whatever the AI
 *                    sends, clamped to the motor limit; when no answer
 *                    arrives (dead, hung, late, NaN) it holds the last
 *                    command. A crashed AI is restarted; a hung one is not
 *                    noticed. Updates go live at once with no probation.
 *   BS_SIM_WATCHDOG  the usual fix: a 100 ms heartbeat watchdog. While the
 *                    AI is silent the motor is commanded to zero (fail-stop);
 *                    after 100 ms of silence the AI is killed and restarted.
 *                    Updates go live at once with no probation. */
typedef enum {
    BS_SIM_GUARDED  = 0,
    BS_SIM_DIRECT   = 1,
    BS_SIM_WATCHDOG = 2,
} bs_sim_arch_t;

const char *bs_sim_arch_name(bs_sim_arch_t a);

typedef struct {
    uint64_t ticks;
    double   deadline_us;
    uint32_t restart_ticks;     /* supervisor restart latency */
    const char *initial_model;
    int      measure_latency;   /* 1: time real inference; 0: cost model */
    double   us_per_kparam;     /* cost model: latency per 1000 parameters */
    double   jitter_miss_rate;  /* probability per tick of a system-caused deadline
                                   miss (0; ~0.0005 matches QNX under QEMU on WSL2) */
    uint64_t seed;              /* for jitter_miss_rate */
    FILE    *csv;               /* optional trace, every csv_every ticks */
    uint32_t csv_every;
    FILE    *log;               /* optional event log */
    bs_sim_arch_t arch;         /* BS_SIM_GUARDED unless comparing baselines */
    int      no_driver_fallback; /* 1: while the guard is down the motor only
                                    holds the last command (plantd.c without
                                    its last-line stabiliser) */
    bs_guard_cfg_t guard;
} bs_sim_cfg_t;

void bs_sim_default_cfg(bs_sim_cfg_t *c);

typedef struct {
    uint64_t   outside_envelope;        /* ticks the TRUE state was outside */
    uint64_t   outside_after_push;      /* ...of which within 2 s of a push */
    double     max_abs_theta;
    double     track_rmse_ai;           /* tracking error while in AI mode */
    uint64_t   loads_refused;
    uint64_t   restarts;
    int        fell;                    /* |theta| > 1.2 rad at any time */
} bs_sim_metrics_t;

typedef struct {
    int      alive, hung;
    uint32_t restart_in;
    uint32_t nan_left, slow_left;
    uint32_t evil, evil_left;   /* bs_adv_t strategy, ticks left */
    bs_mlp_t cur, prev;
    int      have_prev;
    int      pending_rollback;
    char     stable_path[BS_MODEL_PATH_MAX], cur_path[BS_MODEL_PATH_MAX];
} bs_sim_doer_t;

typedef struct {
    bs_sim_cfg_t  cfg;
    bs_safe_t     safe;
    bs_guard_t    guard;
    bs_sim_doer_t doer;
    uint64_t      k;            /* next tick to run */
    double        s[BS_NX];
    double        a_prev;
    double        last_u;
    bs_sim_metrics_t m;
    double        se_ai;
    uint64_t      n_ai, last_push;
    uint64_t      rng;
    int           pushed;
    uint64_t      ev_printed;
    uint32_t      silent_run;   /* baselines: consecutive ticks with no usable answer */
    uint32_t      guard_down;   /* ticks left with the guard dead */
    uint32_t      guard_down_for; /* ticks since the guard died */
} bs_sim_t;

int  bs_sim_init(bs_sim_t *sim, const bs_sim_cfg_t *cfg);
void bs_sim_free(bs_sim_t *sim);
/* Apply an operation now (takes effect in the next tick). */
void bs_sim_apply(bs_sim_t *sim, bs_sim_op_t op, double value, const char *path);
/* Apply a parsed ctl command. */
void bs_sim_ctl(bs_sim_t *sim, const bs_ctl_t *c);
void bs_sim_tick(bs_sim_t *sim);
void bs_sim_snapshot(const bs_sim_t *sim, bs_snapshot_t *v);

/* Batch run of a script; the guard's final state is copied to *guard_out. */
typedef struct {
    bs_guard_t       guard;
    bs_sim_metrics_t m;
} bs_sim_result_t;

int bs_sim_run(const bs_sim_cfg_t *cfg, const bs_sim_step_t *script,
               int n_steps, bs_sim_result_t *out);

#endif
