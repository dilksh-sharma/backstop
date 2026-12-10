/*
 * The guard's decision logic, separated from QNX IPC so it can be unit
 * tested and simulated on any host. backstopd (QNX) feeds it one call per
 * tick; everything that decides what reaches the actuators lives here.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_GUARD_CORE_H
#define BACKSTOP_GUARD_CORE_H

#include <stdint.h>
#include "backstop/types.h"
#include "backstop/safe_ctl.h"
#include "backstop/stats.h"

typedef struct {
    uint32_t recover_cycles;    /* consecutive clean proposals to return to AI (200) */
    uint32_t probation_cycles;  /* clean canary ticks before promotion (10000 = 10 s) */
    uint32_t hang_cycles;       /* consecutive DEADLINE ticks treated as a hang (100) */
    double   canary_env_frac;   /* a model on probation must stay within this fraction
                                   of the envelope (0.3); 1.0 disables the tighter limit */
    uint32_t canary_late_limit; /* consecutive deadline misses that roll back a candidate
                                   that has already answered on time (20 = 20 ms,
                                   longer than a scheduling hiccup) */
    uint32_t canary_miss_budget; /* total deadline misses allowed during probation (50) */
} bs_guard_cfg_t;

extern const bs_guard_cfg_t BS_GUARD_DEFAULT;

/* What arrived from the AI for this tick. */
typedef struct {
    int      alive;         /* doer connection open */
    int      on_time;       /* action arrived before the deadline */
    double   u;             /* proposed action (valid if on_time) */
    uint32_t model_id;      /* model that produced it (valid if on_time) */
    double   latency_us;    /* state reply -> action, if on_time */
} bs_proposal_t;

/* Model lifecycle as the guard sees it. */
typedef enum {
    BS_MODEL_STABLE    = 0, /* running a trusted model */
    BS_MODEL_CANARY    = 1, /* new model on probation */
} bs_model_phase_t;

/* Things the shell must act on after a decision. */
enum {
    BS_ACT_ROLLBACK = 1u << 0,  /* tell the doer to revert to the stable model */
    BS_ACT_PROMOTE  = 1u << 1,  /* canary passed probation; stable := candidate */
    BS_ACT_KILL     = 1u << 2,  /* doer looks hung; kill it so it is restarted */
};

typedef struct {
    double      u;          /* action to send to the plant next tick */
    bs_mode_t   mode;       /* mode after this tick */
    bs_reason_t reason;     /* first failed check, or BS_R_OK */
    uint32_t    actions;    /* BS_ACT_* flags */
} bs_decision_t;

/* One entry in the mode-switch / model event log. */
typedef enum {
    BS_EV_MODE = 0,         /* a = from mode, b = to mode, reason set */
    BS_EV_MODEL_CANARY,     /* a = old id, b = new id */
    BS_EV_MODEL_PROMOTE,    /* a = old id, b = new id */
    BS_EV_MODEL_ROLLBACK,   /* a = bad id, b = restored id, reason set */
    BS_EV_DOER_KILL,        /* reason set */
    BS_EV_NOTE,             /* free text from the shell */
} bs_event_kind_t;

typedef struct {
    uint64_t        seq;
    uint64_t        tick;
    bs_event_kind_t kind;
    bs_reason_t     reason;
    uint32_t        a, b;
    char            text[48];
} bs_event_t;

#define BS_EVENT_RING 256
#define BS_REVOKED_MAX 8

typedef struct {
    bs_guard_cfg_t cfg;
    const bs_safe_t *safe;

    bs_mode_t mode;
    int       forced_safe;
    uint32_t  clean;            /* consecutive clean proposals */
    uint32_t  late_run;         /* consecutive DEADLINE ticks */

    bs_model_phase_t phase;
    uint32_t  stable_id;
    uint32_t  candidate_id;
    uint32_t  revoked_id;       /* last rolled-back model (for display) */
    uint32_t  revoked[BS_REVOKED_MAX];  /* recently rolled-back models; their
                                   actions are refused until reloaded */
    uint32_t  revoked_next;     /* ring position */
    uint32_t  probation_left;
    int       cand_on_time;     /* candidate has answered on time at least once */
    uint32_t  cand_misses;      /* deadline misses during this probation */

    uint64_t  ticks;
    uint64_t  ai_ticks;         /* ticks where AI action was used */
    uint64_t  reason_count[BS_R_COUNT];
    uint64_t  switches;
    uint64_t  rollbacks;
    uint64_t  promotions;
    uint64_t  kills;

    bs_hist_t ai_latency_us;

    bs_event_t events[BS_EVENT_RING];
    uint64_t   event_seq;       /* total events ever logged */
} bs_guard_t;

void bs_guard_init(bs_guard_t *g, const bs_guard_cfg_t *cfg,
                   const bs_safe_t *safe, uint32_t initial_model_id);

/* Decide the action for the next tick given state s (the state the AI was
 * answering) and the AI's proposal. */
bs_decision_t bs_guard_decide(bs_guard_t *g, uint64_t tick,
                              const double s[BS_NX], const bs_proposal_t *p);

/* The shell validated a model file and told the doer to switch to it.
 * Opens probation immediately, so a candidate that never answers on time
 * is still rolled back. */
void bs_guard_begin_canary(bs_guard_t *g, uint64_t tick, uint32_t model_id);

void bs_guard_force_safe(bs_guard_t *g, int on, uint64_t tick);

/* The doer was restarted (always with the stable model). */
void bs_guard_doer_restarted(bs_guard_t *g, uint64_t tick);

void bs_guard_note(bs_guard_t *g, uint64_t tick, const char *text);

/* Format one event as a single text line (no trailing newline needed by
 * caller; one is appended). Returns bytes written excluding NUL. */
int  bs_event_format(const bs_event_t *e, char *buf, int len);

#endif
