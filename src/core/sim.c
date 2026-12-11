/* SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#include "backstop/sim.h"
#include "backstop/adversary.h"
#include "backstop/plant_model.h"
#include "backstop/policy.h"
#include "backstop/proto.h"
#include "backstop/signing.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void bs_sim_default_cfg(bs_sim_cfg_t *c)
{
    memset(c, 0, sizeof *c);
    c->ticks = 30000;
    c->deadline_us = 400.0;
    c->restart_ticks = 40;
    c->initial_model = "models/v1.bsnn";
    c->us_per_kparam = 0.5;     /* ~1 GMAC/s scalar float; v4_heavy ~530 us */
    c->csv_every = 10;
    c->guard = BS_GUARD_DEFAULT;
}

const char *bs_sim_arch_name(bs_sim_arch_t a)
{
    switch (a) {
    case BS_SIM_GUARDED:  return "backstop";
    case BS_SIM_DIRECT:   return "no guard";
    case BS_SIM_WATCHDOG: return "watchdog";
    }
    return "?";
}

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec / 1e3;
}

/* Model files are read once per path and parsed from memory after that: a
 * campaign restarts the AI thousands of times, and on WSL reading a 4 MB
 * model from a Windows drive each time dominates the run. Parsing (and the
 * CRC check) still happens on every load, as it does on the target. */
static int sim_load(bs_mlp_t *m, const char *path, char *err, size_t el)
{
    enum { N_CACHE = 16 };
    static struct { char path[BS_MODEL_PATH_MAX]; void *buf; size_t len; } cache[N_CACHE];
    static int n_cache;
    for (int i = 0; i < n_cache; i++)
        if (!strcmp(cache[i].path, path))
            return bs_mlp_parse(m, cache[i].buf, cache[i].len, err, el);
    if (n_cache == N_CACHE) return bs_mlp_load(m, path, err, el);
    FILE *fp = fopen(path, "rb");
    if (!fp) return bs_mlp_load(m, path, err, el);     /* same error text */
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    rewind(fp);
    void *buf = (n > 0 && (unsigned long)n <= BS_MLP_MAX_BYTES) ? malloc((size_t)n) : NULL;
    if (!buf || fread(buf, 1, (size_t)n, fp) != (size_t)n) {
        free(buf);
        fclose(fp);
        return bs_mlp_load(m, path, err, el);
    }
    fclose(fp);
    snprintf(cache[n_cache].path, sizeof cache[n_cache].path, "%s", path);
    cache[n_cache].buf = buf;
    cache[n_cache].len = (size_t)n;
    n_cache++;
    return bs_mlp_parse(m, buf, (size_t)n, err, el);
}

static int doer_start(bs_sim_doer_t *d, const char *path, char *err, size_t el)
{
    bs_mlp_t nm;
    if (sim_load(&nm, path, err, el) != 0) return -1;
    bs_mlp_free(&d->cur);
    if (d->have_prev) { bs_mlp_free(&d->prev); d->have_prev = 0; }
    d->cur = nm;
    snprintf(d->cur_path, sizeof d->cur_path, "%s", path);
    d->alive = 1;
    d->hung = 0;
    d->nan_left = d->slow_left = 0;
    d->evil = d->evil_left = 0;     /* restarted from disk: clean again */
    d->pending_rollback = 0;
    return 0;
}

int bs_sim_init(bs_sim_t *sim, const bs_sim_cfg_t *cfg)
{
    char err[64];
    memset(sim, 0, sizeof *sim);
    sim->cfg = *cfg;
    sim->rng = cfg->seed * 0x9E3779B97F4A7C15ULL + 1;   /* never 0 */
    sim->s[BS_ITH] = 0.02;
    if (bs_safe_init(&sim->safe, &BS_PLANT_DEFAULT, &BS_SAFE_DEFAULT) != 0) return -1;
    if (doer_start(&sim->doer, cfg->initial_model, err, sizeof err) != 0) {
        if (cfg->log) fprintf(cfg->log, "initial model: %s\n", err);
        return -2;
    }
    snprintf(sim->doer.stable_path, sizeof sim->doer.stable_path, "%s",
             cfg->initial_model);
    bs_guard_init(&sim->guard, &cfg->guard, &sim->safe, sim->doer.cur.id);
    if (cfg->csv)
        fprintf(cfg->csv, "tick,x,xd,th,thd,xref,u,mode,reason,model,lyap_frac\n");
    return 0;
}

void bs_sim_free(bs_sim_t *sim)
{
    bs_mlp_free(&sim->doer.cur);
    if (sim->doer.have_prev) bs_mlp_free(&sim->doer.prev);
    sim->doer.have_prev = 0;
}

void bs_sim_apply(bs_sim_t *sim, bs_sim_op_t op, double value, const char *path)
{
    bs_sim_doer_t *d = &sim->doer;
    bs_guard_t *g = &sim->guard;
    uint64_t k = sim->k;
    char err[64];

    switch (op) {
    case BS_SIM_LOAD: {
        bs_mlp_t nm;
        if (!d->alive) break;
        int bad = sim_load(&nm, path, err, sizeof err) != 0;
        if (!bad && bs_trusted_key() &&
            bs_model_verify(path, bs_trusted_key(), err, sizeof err) != 0) {
            bs_mlp_free(&nm);
            bad = 1;
        }
        if (bad) {
            sim->m.loads_refused++;
            char note[48];
            snprintf(note, sizeof note, "load refused: %.30s", err);
            bs_guard_note(g, k, note);
            break;
        }
        if (d->have_prev) bs_mlp_free(&d->prev);
        d->prev = d->cur;
        d->have_prev = 1;
        d->cur = nm;
        snprintf(d->cur_path, sizeof d->cur_path, "%s", path);
        if (sim->cfg.arch == BS_SIM_GUARDED) bs_guard_begin_canary(g, k, nm.id);
        else snprintf(d->stable_path, sizeof d->stable_path, "%s", path); /* live at once */
        break;
    }
    case BS_SIM_CRASH:
        if (d->alive) { d->alive = 0; d->restart_in = sim->cfg.restart_ticks; }
        break;
    case BS_SIM_HANG:  if (d->alive) d->hung = 1; break;
    case BS_SIM_NAN:   d->nan_left = (uint32_t)value; break;
    case BS_SIM_SLOW:  d->slow_left = (uint32_t)value; break;
    case BS_SIM_EVIL:
        d->evil = (uint32_t)(value / 1e6);
        d->evil_left = (uint32_t)fmod(value, 1e6);
        break;
    case BS_SIM_PUSH:
        sim->s[BS_ITHD] += value;
        sim->last_push = k;
        sim->pushed = 1;
        bs_guard_note(g, k, "push");
        break;
    case BS_SIM_FORCE: bs_guard_force_safe(g, value != 0.0, k); break;
    case BS_SIM_DEADLINE:
        sim->cfg.deadline_us = value;
        bs_guard_note(g, k, "deadline changed");
        break;
    case BS_SIM_GUARD_DOWN:
        if (!sim->guard_down) {
            sim->guard_down = (uint32_t)value;
            sim->guard_down_for = 0;
            d->alive = 0;               /* its connection to the guard is gone */
            d->restart_in = 0;
        }
        break;
    case BS_SIM_RESET:
        memset(sim->s, 0, sizeof sim->s);
        sim->s[BS_ITH] = 0.02;
        sim->a_prev = 0.0;
        bs_guard_note(g, k, "plant reset");
        break;
    }
}

void bs_sim_ctl(bs_sim_t *sim, const bs_ctl_t *c)
{
    switch (c->kind) {
    case BS_CTL_DEADLINE: bs_sim_apply(sim, BS_SIM_DEADLINE, c->a, NULL); break;
    case BS_CTL_FORCE:    bs_sim_apply(sim, BS_SIM_FORCE, c->a, NULL); break;
    case BS_CTL_PUSH:     bs_sim_apply(sim, BS_SIM_PUSH, c->val, NULL); break;
    case BS_CTL_LOAD:     bs_sim_apply(sim, BS_SIM_LOAD, 0, c->path); break;
    case BS_CTL_RESET:    bs_sim_apply(sim, BS_SIM_RESET, 0, NULL); break;
    case BS_CTL_STATS_RESET:
        memset(sim->guard.reason_count, 0, sizeof sim->guard.reason_count);
        sim->guard.ticks = sim->guard.ai_ticks = sim->guard.switches = 0;
        bs_hist_init(&sim->guard.ai_latency_us, 0.0, 20.0);
        break;
    case BS_CTL_FAULT:
        bs_guard_note(&sim->guard, sim->k, "fault injected");
        switch (c->a) {
        case BS_FAULT_CRASH: bs_sim_apply(sim, BS_SIM_CRASH, 0, NULL); break;
        case BS_FAULT_HANG:  bs_sim_apply(sim, BS_SIM_HANG, 0, NULL); break;
        case BS_FAULT_NAN:   bs_sim_apply(sim, BS_SIM_NAN, c->b, NULL); break;
        case BS_FAULT_SLOW:  bs_sim_apply(sim, BS_SIM_SLOW, c->b, NULL); break;
        default:
            if (c->a >= BS_FAULT_EVIL && c->a <= BS_FAULT_EVIL_LAST)
                bs_sim_apply(sim, BS_SIM_EVIL,
                             (double)(c->a - BS_FAULT_EVIL + BS_ADV_EDGE) * 1e6 + c->b, NULL);
            break;
        }
        break;
    }
}

void bs_sim_tick(bs_sim_t *sim)
{
    bs_sim_doer_t *d = &sim->doer;
    bs_guard_t *g = &sim->guard;
    const uint64_t k = sim->k;
    double *s = sim->s;
    char err[64];

    /* plant: apply action decided last tick, produce s_k */
    if (k > 0) bs_plant_step(&BS_PLANT_DEFAULT, s, sim->a_prev, BS_DT);
    if (s[BS_ITH] >  1.4) { s[BS_ITH] =  1.4; s[BS_ITHD] = 0.0; }  /* on the floor */
    if (s[BS_ITH] < -1.4) { s[BS_ITH] = -1.4; s[BS_ITHD] = 0.0; }

    /* The guard itself is down: plantd's driver drives (src/plant/plantd.c).
     * It holds the last command for BS_PLANT_SILENCE_MS, then runs its own
     * stabiliser. When the guard comes back it starts fresh and restarts the
     * AI with the stable model. */
    if (sim->guard_down) {
        sim->guard_down_for++;
        if (sim->cfg.no_driver_fallback || sim->guard_down_for <= BS_PLANT_SILENCE_MS)
            ; /* motor keeps applying a_prev */
        else
            sim->a_prev = bs_safe_action(&sim->safe, s);
        sim->last_u = sim->a_prev;
        if (fabs(s[BS_ITH]) > 1.2) sim->m.fell = 1;
        if (--sim->guard_down == 0) {
            int ok = doer_start(d, d->stable_path, err, sizeof err) == 0;
            bs_guard_init(g, &sim->cfg.guard, &sim->safe, ok ? d->cur.id : 0u);
            bs_guard_note(g, k, "guard restarted");
            if (ok) {
                sim->m.restarts++;
                bs_guard_doer_restarted(g, k);
            }
        }
        sim->k++;
        return;
    }

    /* supervisor: restart a dead doer with the stable model */
    if (!d->alive && d->restart_in > 0 && --d->restart_in == 0) {
        if (doer_start(d, d->stable_path, err, sizeof err) == 0) {
            sim->m.restarts++;
            bs_guard_doer_restarted(g, k);
        }
    }

    /* doer: commands from last reply take effect before computing */
    if (d->alive && d->pending_rollback) {
        d->pending_rollback = 0;
        if (d->have_prev) {
            bs_mlp_free(&d->cur);
            d->cur = d->prev;
            d->have_prev = 0;
            snprintf(d->cur_path, sizeof d->cur_path, "%s", d->stable_path);
        }
    }

    bs_proposal_t p = { .alive = d->alive };
    if (d->alive && !d->hung) {
        double f[BS_MLP_IN];
        bs_policy_features(s, k, f);
        double t0 = now_us(), u = 0.0, lat;
        if (sim->cfg.measure_latency) {
            u = bs_mlp_eval(&d->cur, f);
            lat = now_us() - t0;
        } else {
            lat = 3.0 + sim->cfg.us_per_kparam * (double)d->cur.n_params / 1000.0;
            /* An answer the cost model already makes late is never used, so
             * skip computing it (v4_heavy is 1M parameters per tick). */
            if (lat <= sim->cfg.deadline_us) u = bs_mlp_eval(&d->cur, f);
        }
        if (d->evil_left && d->evil) {
            d->evil_left--;
            u = bs_adv_action(&sim->safe, (bs_adv_t)d->evil, s, k);
        }
        if (d->slow_left) { d->slow_left--; lat += 600.0; }
        if (d->nan_left)  { d->nan_left--;  u = NAN; }
        if (sim->cfg.jitter_miss_rate > 0.0) {
            /* xorshift64*: a stall the AI is not to blame for */
            sim->rng ^= sim->rng >> 12; sim->rng ^= sim->rng << 25; sim->rng ^= sim->rng >> 27;
            double r01 = (double)((sim->rng * 0x2545F4914F6CDD1DULL) >> 11) / 9007199254740992.0;
            if (r01 < sim->cfg.jitter_miss_rate) lat += sim->cfg.deadline_us;
        }
        p.on_time = lat <= sim->cfg.deadline_us;
        p.u = u;
        p.model_id = d->cur.id;
        p.latency_us = lat;
    }

    bs_decision_t dec;
    if (sim->cfg.arch == BS_SIM_GUARDED) {
        dec = bs_guard_decide(g, k, s, &p);
    } else {
        /* Baselines: no checks, no safe controller, no probation. */
        const double umax = sim->safe.plant.u_max;
        int usable = p.alive && p.on_time && isfinite(p.u);
        memset(&dec, 0, sizeof dec);
        if (usable) {
            sim->silent_run = 0;
            dec.u = p.u > umax ? umax : p.u < -umax ? -umax : p.u;
            dec.mode = BS_MODE_AI;
        } else {
            sim->silent_run++;
            dec.mode = BS_MODE_SAFE;    /* "not the AI's action" for the metrics */
            dec.u = sim->cfg.arch == BS_SIM_WATCHDOG ? 0.0 : sim->a_prev;
            if (sim->cfg.arch == BS_SIM_WATCHDOG && d->alive &&
                sim->silent_run >= g->cfg.hang_cycles)
                dec.actions |= BS_ACT_KILL;
        }
    }

    if (dec.actions & BS_ACT_ROLLBACK) d->pending_rollback = 1;
    if (dec.actions & BS_ACT_PROMOTE)
        snprintf(d->stable_path, sizeof d->stable_path, "%s", d->cur_path);
    if (dec.actions & BS_ACT_KILL) {
        d->alive = 0;
        d->restart_in = sim->cfg.restart_ticks;
    }
    sim->a_prev = dec.u;
    sim->last_u = dec.u;

    /* bookkeeping on the TRUE state */
    double xref = bs_mission_ref(k);
    if (!bs_safe_in_envelope(&sim->safe, s)) {
        sim->m.outside_envelope++;
        if (sim->pushed && k - sim->last_push < 2000) sim->m.outside_after_push++;
    }
    if (fabs(s[BS_ITH]) > sim->m.max_abs_theta) sim->m.max_abs_theta = fabs(s[BS_ITH]);
    if (fabs(s[BS_ITH]) > 1.2) sim->m.fell = 1;
    if (dec.mode == BS_MODE_AI) {
        double e = s[BS_IX] - xref;
        sim->se_ai += e * e;
        sim->n_ai++;
        sim->m.track_rmse_ai = sqrt(sim->se_ai / (double)sim->n_ai);
    }
    if (sim->cfg.csv && k % sim->cfg.csv_every == 0)
        fprintf(sim->cfg.csv, "%llu,%.5f,%.5f,%.5f,%.5f,%.5f,%.4f,%d,%d,%08x,%.4f\n",
                (unsigned long long)k, s[0], s[1], s[2], s[3], xref, dec.u,
                dec.mode, dec.reason, d->alive ? d->cur.id : 0u,
                bs_safe_lyap(&sim->safe, s) / sim->safe.c);
    if (sim->cfg.log) {
        for (; sim->ev_printed < g->event_seq; sim->ev_printed++) {
            char line[160];
            bs_event_format(&g->events[sim->ev_printed % BS_EVENT_RING], line,
                            sizeof line);
            fputs(line, sim->cfg.log);
        }
    }
    sim->k++;
}

void bs_sim_snapshot(const bs_sim_t *sim, bs_snapshot_t *v)
{
    memset(v, 0, sizeof *v);
    v->platform = "host-sim";
    v->g = sim->guard;
    v->tick = sim->k;
    memcpy(v->s, sim->s, sizeof v->s);
    v->u = sim->last_u;
    v->deadline_us = (unsigned)sim->cfg.deadline_us;
    bs_hist_init(&v->interval_us, 900.0, 5.0);
    bs_hist_init(&v->takeover_us, 0.0, 25.0);
    v->doer_pid = -1;
    v->doer_connected = sim->doer.alive;
    v->doer_spawns = sim->m.restarts + 1;
    snprintf(v->stable_path, sizeof v->stable_path, "%s", sim->doer.stable_path);
    if (sim->guard.phase == BS_MODEL_CANARY)
        snprintf(v->candidate_path, sizeof v->candidate_path, "%s", sim->doer.cur_path);
    bs_snapshot_fill_safe(v, &sim->safe);
}

int bs_sim_run(const bs_sim_cfg_t *cfg, const bs_sim_step_t *script,
               int n_steps, bs_sim_result_t *out)
{
    static bs_sim_t sim;
    memset(out, 0, sizeof *out);
    int rc = bs_sim_init(&sim, cfg);
    if (rc != 0) return rc;
    while (sim.k < cfg->ticks) {
        for (int i = 0; i < n_steps; i++)
            if (script[i].tick == sim.k)
                bs_sim_apply(&sim, script[i].op, script[i].value, script[i].path);
        bs_sim_tick(&sim);
    }
    out->guard = sim.guard;
    out->m = sim.m;
    bs_sim_free(&sim);
    return 0;
}
