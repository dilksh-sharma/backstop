/* SPDX-License-Identifier: Apache-2.0 */
#include "backstop/guard_core.h"
#include "backstop/plant_model.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

const bs_guard_cfg_t BS_GUARD_DEFAULT = {
    .recover_cycles   = 200,
    .probation_cycles = 10000,
    .hang_cycles      = 100,
    .canary_env_frac  = 0.3,
    .canary_late_limit = 20,
    .canary_miss_budget = 50,
};

static const char *const reason_names[BS_R_COUNT] = {
    "OK", "DEAD", "DEADLINE", "RANGE", "ENVELOPE", "FORCED", "REVOKED",
};

const char *bs_reason_name(bs_reason_t r)
{
    return (unsigned)r < BS_R_COUNT ? reason_names[r] : "?";
}

const char *bs_mode_name(bs_mode_t m)
{
    return m == BS_MODE_AI ? "AI" : "SAFE";
}

static bs_event_t *ev_push(bs_guard_t *g, uint64_t tick, bs_event_kind_t kind,
                           bs_reason_t reason, uint32_t a, uint32_t b)
{
    bs_event_t *e = &g->events[g->event_seq % BS_EVENT_RING];
    memset(e, 0, sizeof *e);
    e->seq = g->event_seq++;
    e->tick = tick;
    e->kind = kind;
    e->reason = reason;
    e->a = a;
    e->b = b;
    return e;
}

void bs_guard_init(bs_guard_t *g, const bs_guard_cfg_t *cfg,
                   const bs_safe_t *safe, uint32_t initial_model_id)
{
    memset(g, 0, sizeof *g);
    g->cfg = *cfg;
    g->safe = safe;
    g->mode = BS_MODE_SAFE;         /* the AI earns control */
    g->phase = BS_MODEL_STABLE;
    g->stable_id = initial_model_id;
    bs_hist_init(&g->ai_latency_us, 0.0, 20.0);
}

static int is_revoked(const bs_guard_t *g, uint32_t id)
{
    for (int i = 0; i < BS_REVOKED_MAX; i++)
        if (id && g->revoked[i] == id) return 1;
    return 0;
}

static void rollback(bs_guard_t *g, uint64_t tick, bs_reason_t why,
                     bs_decision_t *d)
{
    ev_push(g, tick, BS_EV_MODEL_ROLLBACK, why, g->candidate_id, g->stable_id);
    g->revoked_id = g->candidate_id;
    if (!is_revoked(g, g->candidate_id)) {
        /* a free slot if there is one; otherwise forget the oldest */
        int slot = -1;
        for (int i = 0; i < BS_REVOKED_MAX && slot < 0; i++)
            if (!g->revoked[i]) slot = i;
        if (slot < 0) slot = (int)(g->revoked_next++ % BS_REVOKED_MAX);
        g->revoked[slot] = g->candidate_id;
    }
    g->candidate_id = 0;
    g->phase = BS_MODEL_STABLE;
    g->probation_left = 0;
    g->rollbacks++;
    d->actions |= BS_ACT_ROLLBACK;
}

bs_decision_t bs_guard_decide(bs_guard_t *g, uint64_t tick,
                              const double s[BS_NX], const bs_proposal_t *p)
{
    bs_decision_t d = { 0 };
    bs_reason_t r = BS_R_OK;
    const double umax = g->safe->plant.u_max;

    /* --- the checks, in order; first failure wins --- */
    if (!p->alive) {
        r = BS_R_DEAD;
    } else if (!p->on_time) {
        r = BS_R_DEADLINE;
    } else if (is_revoked(g, p->model_id) ||
               (g->phase == BS_MODEL_CANARY && p->model_id != g->candidate_id &&
                p->model_id != g->stable_id)) {
        /* Found by tools/bs_verify: with a single revoked slot, a model
         * rolled back earlier could answer while another was on probation
         * and drive the robot without being on probation itself. */
        r = BS_R_REVOKED;
    } else if (!isfinite(p->u) || fabs(p->u) > umax) {
        r = BS_R_RANGE;
    } else {
        double s1[BS_NX];
        memcpy(s1, s, sizeof s1);
        bs_plant_step(&g->safe->plant, s1, p->u, BS_DT);
        if (!bs_safe_in_envelope(g->safe, s1)) {
            r = BS_R_ENVELOPE;
        } else if (g->phase == BS_MODEL_CANARY && p->model_id == g->candidate_id &&
                   bs_safe_lyap_motion(g->safe, s1) > g->cfg.canary_env_frac * g->safe->c) {
            /* A model on probation gets a tighter envelope: good models stay
             * far inside it, while a subtly wrong one drifts out of it long
             * before it could reach the real edge. */
            r = BS_R_ENVELOPE;
        }    }

    if (p->alive && p->on_time) bs_hist_add(&g->ai_latency_us, p->latency_us);

    /* --- hang detection: a live doer that keeps missing deadlines --- */
    if (r == BS_R_DEADLINE) {
        if (++g->late_run == g->cfg.hang_cycles) {
            d.actions |= BS_ACT_KILL;
            g->kills++;
            ev_push(g, tick, BS_EV_DOER_KILL, BS_R_DEADLINE, g->late_run, 0);
        }
    } else {
        g->late_run = 0;
    }

    /* --- model lifecycle --- */
    if (r != BS_R_REVOKED && p->alive && p->on_time &&
        g->phase == BS_MODEL_STABLE && p->model_id != g->stable_id) {
        /* a model we did not install: treat it as a candidate */
        bs_guard_begin_canary(g, tick, p->model_id);
    }
    if (g->phase == BS_MODEL_CANARY) {
        if (p->alive && p->on_time && p->model_id == g->candidate_id)
            g->cand_on_time = 1;
        /* Failures while a candidate is installed are blamed on it. A
         * deadline miss counts at once if the candidate has never answered
         * in time (too slow to ever work); after that only a run of misses
         * (or too many in total) does, since an isolated miss can be the
         * system's fault and is already covered by the safe controller. */
        if (r == BS_R_DEADLINE) g->cand_misses++;
        int blame_late = r == BS_R_DEADLINE &&
            (!g->cand_on_time || g->late_run >= g->cfg.canary_late_limit ||
             g->cand_misses > g->cfg.canary_miss_budget);
        if (r == BS_R_DEAD || blame_late || r == BS_R_RANGE ||
            r == BS_R_ENVELOPE) {
            rollback(g, tick, r, &d);
        } else if (r == BS_R_OK && p->model_id == g->candidate_id &&
                   --g->probation_left == 0) {
            ev_push(g, tick, BS_EV_MODEL_PROMOTE, BS_R_OK, g->stable_id,
                    g->candidate_id);
            g->stable_id = g->candidate_id;
            g->candidate_id = 0;
            g->phase = BS_MODEL_STABLE;
            g->promotions++;
            d.actions |= BS_ACT_PROMOTE;
        }
    }

    /* --- operator override, applied after checks so shadow stats stay real --- */
    if (r == BS_R_OK && g->forced_safe) r = BS_R_FORCED;

    /* --- mode with hysteresis --- */
    bs_mode_t prev = g->mode;
    if (r != BS_R_OK) {
        g->clean = 0;
        g->mode = BS_MODE_SAFE;
    } else {
        if (g->clean < UINT32_MAX) g->clean++;
        if (g->mode == BS_MODE_SAFE && g->clean >= g->cfg.recover_cycles)
            g->mode = BS_MODE_AI;
    }
    if (g->mode != prev) {
        g->switches++;
        ev_push(g, tick, BS_EV_MODE, r, prev, g->mode);
    }

    d.mode = g->mode;
    d.reason = r;
    d.u = (g->mode == BS_MODE_AI) ? p->u : bs_safe_action(g->safe, s);

    g->ticks++;
    g->reason_count[r]++;
    if (g->mode == BS_MODE_AI) g->ai_ticks++;
    return d;
}

void bs_guard_begin_canary(bs_guard_t *g, uint64_t tick, uint32_t model_id)
{
    if (model_id == g->stable_id) return;
    g->phase = BS_MODEL_CANARY;
    g->candidate_id = model_id;
    g->probation_left = g->cfg.probation_cycles;
    g->cand_on_time = 0;
    g->cand_misses = 0;
    if (g->revoked_id == model_id) g->revoked_id = 0;   /* explicit retry */
    for (int i = 0; i < BS_REVOKED_MAX; i++)
        if (g->revoked[i] == model_id) g->revoked[i] = 0;
    ev_push(g, tick, BS_EV_MODEL_CANARY, BS_R_OK, g->stable_id, model_id);
}

void bs_guard_force_safe(bs_guard_t *g, int on, uint64_t tick)
{
    if (g->forced_safe == !!on) return;
    g->forced_safe = !!on;
    bs_guard_note(g, tick, on ? "operator forced SAFE" : "operator released");
}

void bs_guard_doer_restarted(bs_guard_t *g, uint64_t tick)
{
    g->late_run = 0;
    bs_guard_note(g, tick, "doer restarted");
}

void bs_guard_note(bs_guard_t *g, uint64_t tick, const char *text)
{
    bs_event_t *e = ev_push(g, tick, BS_EV_NOTE, BS_R_OK, 0, 0);
    snprintf(e->text, sizeof e->text, "%s", text);
}

int bs_event_format(const bs_event_t *e, char *buf, int len)
{
    int r;
    switch (e->kind) {
    case BS_EV_MODE:
        r = snprintf(buf, (size_t)len, "%llu tick=%llu mode %s->%s reason=%s\n",
                     (unsigned long long)e->seq, (unsigned long long)e->tick,
                     bs_mode_name((bs_mode_t)e->a), bs_mode_name((bs_mode_t)e->b),
                     bs_reason_name(e->reason));
        break;
    case BS_EV_MODEL_CANARY:
        r = snprintf(buf, (size_t)len,
                     "%llu tick=%llu model canary %08x->%08x\n",
                     (unsigned long long)e->seq, (unsigned long long)e->tick,
                     e->a, e->b);
        break;
    case BS_EV_MODEL_PROMOTE:
        r = snprintf(buf, (size_t)len,
                     "%llu tick=%llu model promote %08x->%08x\n",
                     (unsigned long long)e->seq, (unsigned long long)e->tick,
                     e->a, e->b);
        break;
    case BS_EV_MODEL_ROLLBACK:
        r = snprintf(buf, (size_t)len,
                     "%llu tick=%llu model rollback %08x->%08x reason=%s\n",
                     (unsigned long long)e->seq, (unsigned long long)e->tick,
                     e->a, e->b, bs_reason_name(e->reason));
        break;
    case BS_EV_DOER_KILL:
        r = snprintf(buf, (size_t)len,
                     "%llu tick=%llu doer kill hung late_ticks=%u\n",
                     (unsigned long long)e->seq, (unsigned long long)e->tick,
                     e->a);
        break;
    default:
        r = snprintf(buf, (size_t)len, "%llu tick=%llu note %s\n",
                     (unsigned long long)e->seq, (unsigned long long)e->tick,
                     e->text);
        break;
    }
    if (r < 0) return 0;
    return r < len ? r : len - 1;
}
