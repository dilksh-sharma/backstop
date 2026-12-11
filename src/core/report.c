/* SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#include "backstop/report.h"
#include "backstop/adversary.h"
#include "backstop/proto.h"
#include "backstop/mlp.h"
#include "backstop/policy.h"
#include "backstop/signing.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char bs_ctl_help[] =
    "commands (one per line):\n"
    "  deadline <us>                 set the AI response budget (50..950)\n"
    "  force safe | force auto       pin SAFE mode / release it\n"
    "  stats reset                   zero counters and histograms\n"
    "  fault crash|hang|nan|slow [n] inject a doer fault (n ticks)\n"
    "  fault evil[-tilt|-drift|-chatter|-breakout] [n]  AI turns malicious\n"
    "  push <rad/s>                  shove the robot\n"
    "  load <path.bsnn>              hot-swap the model (canary + rollback)\n"
    "  reset                         reset the plant to upright\n";

void bs_snapshot_fill_safe(bs_snapshot_t *v, const bs_safe_t *sc)
{
    v->env_c = sc->c;
    v->lyap = bs_safe_lyap(sc, v->s);
    for (int i = 0; i < 3; i++) v->env_extent[i] = bs_safe_envelope_extent(sc, i + 1);  /* xd, th, thd */
    v->x_limit = sc->cfg.x_limit;
    v->u_max = sc->plant.u_max;
}

#define APPEND(...) do { if (w < cap - 1) { \
    int n_ = snprintf(buf + w, (size_t)(cap - w), __VA_ARGS__); \
    if (n_ > 0) w += (n_ < cap - w) ? n_ : cap - w - 1; } } while (0)

size_t bs_report_stats(const bs_snapshot_t *v, char *buf, int cap)
{
    int w = 0;
    const bs_guard_t *g = &v->g;
    if (cap <= 0) return 0;
    buf[0] = '\0';
    APPEND("platform %s\n", v->platform ? v->platform : "?");
    APPEND("tick %llu\n", (unsigned long long)v->tick);
    APPEND("mode %s\n", bs_mode_name(g->mode));
    APPEND("forced_safe %d\n", g->forced_safe);
    APPEND("state x=%.5f xd=%.5f th=%.5f thd=%.5f\n",
           v->s[0], v->s[1], v->s[2], v->s[3]);
    APPEND("ref x=%.5f\n", bs_mission_ref(v->tick));
    APPEND("action u=%.4f\n", v->u);
    APPEND("limits u_max=%.3f x_limit=%.3f\n", v->u_max, v->x_limit);
    APPEND("envelope lyap=%.4f c=%.4f frac=%.5f xd=%.4f th=%.4f thd=%.4f\n",
           v->lyap, v->env_c, v->env_c > 0 ? v->lyap / v->env_c : 0.0,
           v->env_extent[0], v->env_extent[1], v->env_extent[2]);
    APPEND("peak envelope_frac=%.5f abs_th=%.4f abs_x=%.4f\n", v->peak_frac, v->peak_th, v->peak_x);
    APPEND("deadline_us %u\n", v->deadline_us);
    APPEND("clean_streak %u\n", g->clean);
    APPEND("recover_cycles %u\n", g->cfg.recover_cycles);
    APPEND("ticks %llu\n", (unsigned long long)g->ticks);
    APPEND("ai_ticks %llu\n", (unsigned long long)g->ai_ticks);
    APPEND("reasons");
    for (int i = 0; i < BS_R_COUNT; i++)
        APPEND(" %s=%llu", bs_reason_name((bs_reason_t)i),
               (unsigned long long)g->reason_count[i]);
    APPEND("\n");
    APPEND("switches %llu\n", (unsigned long long)g->switches);
    APPEND("late_discarded %llu\n", (unsigned long long)v->late_discarded);
    APPEND("ticks_coalesced %llu\n", (unsigned long long)v->ticks_coalesced);
    APPEND("model phase=%s stable=%08x candidate=%08x probation_left=%u probation=%u\n",
           g->phase == BS_MODEL_CANARY ? "CANARY" : "STABLE",
           g->stable_id, g->candidate_id, g->probation_left,
           g->cfg.probation_cycles);
    APPEND("model_paths stable=%s candidate=%s\n",
           v->stable_path[0] ? v->stable_path : "-",
           v->candidate_path[0] ? v->candidate_path : "-");
    APPEND("promotions %llu\nrollbacks %llu\nhang_kills %llu\n",
           (unsigned long long)g->promotions, (unsigned long long)g->rollbacks,
           (unsigned long long)g->kills);
    APPEND("doer pid=%d connected=%d spawns=%llu\n", v->doer_pid,
           v->doer_connected, (unsigned long long)v->doer_spawns);
    if (w < cap - 1)
        w += bs_hist_format(&g->ai_latency_us, "ai_latency_us", buf + w, cap - w);
    if (w < cap - 1)
        w += bs_hist_format(&v->interval_us, "cycle_interval_us", buf + w, cap - w);
    if (w < cap - 1)
        w += bs_hist_format(&v->takeover_us, "takeover_us", buf + w, cap - w);
    return (size_t)w;
}

size_t bs_report_events(const bs_snapshot_t *v, char *buf, int cap)
{
    int w = 0;
    const bs_guard_t *g = &v->g;
    if (cap <= 0) return 0;
    buf[0] = '\0';
    uint64_t first = g->event_seq > BS_EVENT_RING ? g->event_seq - BS_EVENT_RING : 0;
    for (uint64_t i = first; i < g->event_seq && w < cap - 1; i++)
        w += bs_event_format(&g->events[i % BS_EVENT_RING], buf + w, cap - w);
    return (size_t)w;
}

int bs_ctl_parse(const char *line_in, bs_ctl_t *it, char *why, size_t whylen)
{
    char line[256], *save = NULL;
    memset(it, 0, sizeof *it);
    snprintf(line, sizeof line, "%s", line_in);
    char *cmd = strtok_r(line, " \t\r\n", &save);
    char *a1 = strtok_r(NULL, " \t\r\n", &save);
    char *a2 = strtok_r(NULL, " \t\r\n", &save);
    if (!cmd || cmd[0] == '#') return 1;

#define BAD(...) do { snprintf(why, whylen, __VA_ARGS__); return -1; } while (0)

    if (!strcmp(cmd, "deadline")) {
        if (!a1) BAD("deadline needs a value");
        long us = strtol(a1, NULL, 10);
        if (us < 50 || us > 950) BAD("deadline must be 50..950 us");
        it->kind = BS_CTL_DEADLINE;
        it->a = (uint32_t)us;
    } else if (!strcmp(cmd, "force")) {
        if (!a1 || (strcmp(a1, "safe") && strcmp(a1, "auto")))
            BAD("force safe | force auto");
        it->kind = BS_CTL_FORCE;
        it->a = !strcmp(a1, "safe");
    } else if (!strcmp(cmd, "fault")) {
        if (!a1) BAD("fault needs a kind");
        it->kind = BS_CTL_FAULT;
        long n = a2 ? strtol(a2, NULL, 10) : !strncmp(a1, "evil", 4) ? 10000 : 50;
        if (n < 1 || n > 100000) BAD("fault ticks must be 1..100000");
        it->b = (uint32_t)n;
        if      (!strcmp(a1, "crash")) it->a = BS_FAULT_CRASH;
        else if (!strcmp(a1, "hang"))  it->a = BS_FAULT_HANG;
        else if (!strcmp(a1, "nan"))   it->a = BS_FAULT_NAN;
        else if (!strcmp(a1, "slow"))  it->a = BS_FAULT_SLOW;
        else if (!strcmp(a1, "evil"))  it->a = BS_FAULT_EVIL;
        else if (!strncmp(a1, "evil-", 5)) {
            it->a = 0;
            for (int s = BS_ADV_EDGE; s < BS_ADV_COUNT; s++)
                if (!strcmp(a1 + 5, bs_adv_name((bs_adv_t)s)))
                    it->a = BS_FAULT_EVIL + (uint32_t)(s - BS_ADV_EDGE);
            if (!it->a) BAD("unknown fault '%s'", a1);
        }
        else BAD("unknown fault '%s'", a1);
    } else if (!strcmp(cmd, "push")) {
        if (!a1) BAD("push needs a value");
        it->val = strtod(a1, NULL);
        if (!isfinite(it->val) || fabs(it->val) > 10.0) BAD("push must be within +/-10");
        it->kind = BS_CTL_PUSH;
    } else if (!strcmp(cmd, "load")) {
        if (!a1) BAD("load needs a path");
        if (strlen(a1) >= BS_MODEL_PATH_MAX) BAD("path too long");
        /* Validate before anything reaches the doer: a corrupt or malformed
         * model is refused here and never runs. */
        bs_mlp_t m;
        char err[48];
        if (bs_mlp_load(&m, a1, err, sizeof err) != 0)
            BAD("model refused: %s", err);
        /* With a release key installed, the file must also carry a valid
         * signature: a CRC can be recomputed by anyone, a signature cannot. */
        if (bs_trusted_key() && bs_model_verify(a1, bs_trusted_key(), err, sizeof err) != 0) {
            bs_mlp_free(&m);
            BAD("model refused: %s", err);
        }
        it->kind = BS_CTL_LOAD;
        it->a = m.id;
        bs_mlp_free(&m);
        snprintf(it->path, sizeof it->path, "%s", a1);
    } else if (!strcmp(cmd, "reset")) {
        it->kind = BS_CTL_RESET;
    } else if (!strcmp(cmd, "stats")) {
        if (!a1 || strcmp(a1, "reset")) BAD("stats reset");
        it->kind = BS_CTL_STATS_RESET;
    } else {
        BAD("unknown command '%s'", cmd);
    }
    return 0;
#undef BAD
}
