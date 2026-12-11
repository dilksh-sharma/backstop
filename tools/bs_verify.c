/*
 * bs_verify - exhaustive check of the guard's decision logic.
 *
 *   bs_verify [-R recover] [-P probation] [-H hang] [-L late_limit] [-B miss_budget]
 *
 * Explores every state the guard (bs_guard_decide and friends, the real code
 * from src/core/guard_core.c) can reach under every possible sequence of
 * per-tick inputs, breadth first, until no new state appears. Each tick the
 * environment may:
 *
 *   - report the AI dead, or late,
 *   - deliver an answer from any of three models (stable, candidates, a
 *     revoked one: the ids are symbolic, every combination is explored),
 *     whose action is one of: well inside the envelope, inside it but outside
 *     the tighter probation band, leaving the envelope, beyond the motor
 *     limit, NaN, or infinite (concrete states/actions found at start-up),
 *   - start probation for any model, force SAFE on or off, or restart the AI.
 *
 * On every transition an independent monitor checks:
 *
 *   S1  the motor command is finite and within the motor limit;
 *   S2  an AI action reaches the motor only if the AI is alive, on time, the
 *       action is finite, within the limit, keeps the next state inside the
 *       recoverable envelope, and the operator has not forced SAFE;
 *   S3  ...and, for a model on probation, inside the tighter probation band;
 *   S4  otherwise the motor gets exactly the safe controller's action;
 *   S5  control returns to the AI only after `recover` consecutive clean
 *       answers;
 *   S6  the AI is killed exactly when it has been late `hang` ticks in a row;
 *   S7  a model is promoted only after `probation` clean answers of its own,
 *       and never after it produced a bad answer or the AI died under it;
 *   S8  an answer from a rolled-back model never controls the robot as a
 *       trusted model: only again under probation;
 *   S9  bookkeeping: on probation <=> a candidate is set, candidate != stable,
 *       probation counter in range.
 *
 * Unbounded counters are capped where the logic only compares them against
 * a threshold below the cap, which keeps the state space finite without
 * changing behaviour. A long random walk with an uncapped guard checks that
 * claim: the capped and uncapped guards must decide identically.
 *
 * A violation prints the shortest input sequence that produces it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "backstop/guard_core.h"
#include "backstop/plant_model.h"
#include "backstop/safe_ctl.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* inputs                                                              */

enum { U_BAND, U_MID, U_OUT, U_RANGE, U_NAN, U_INF, N_UCLASS };
static const char *const UCLASS_NAME[N_UCLASS] = {
    "in-band", "outside-probation-band", "leaves-envelope", "over-limit", "NaN", "inf",
};
#define N_MODELS 3      /* ids 1..3 */

enum {
    IN_DEAD = 0,
    IN_LATE,
    IN_ANS0,                                    /* IN_ANS0 + (m-1)*N_UCLASS + class */
    IN_CANARY0 = IN_ANS0 + N_MODELS * N_UCLASS, /* IN_CANARY0 + (m-1) */
    IN_FORCE_ON = IN_CANARY0 + N_MODELS,
    IN_FORCE_OFF,
    IN_RESTART,
    N_INPUTS
};

/* A concrete (state, action) pair for each action class. */
static double S_OF[N_UCLASS][BS_NX], U_OF[N_UCLASS];
static bs_safe_t SAFE;
static bs_guard_cfg_t CFG;

static void input_name(int in, char *buf, size_t n)
{
    if (in == IN_DEAD) snprintf(buf, n, "AI dead");
    else if (in == IN_LATE) snprintf(buf, n, "AI late");
    else if (in < IN_CANARY0) {
        int k = in - IN_ANS0;
        snprintf(buf, n, "model %d answers %s", k / N_UCLASS + 1, UCLASS_NAME[k % N_UCLASS]);
    } else if (in < IN_FORCE_ON) snprintf(buf, n, "operator loads model %d (probation)", in - IN_CANARY0 + 1);
    else if (in == IN_FORCE_ON) snprintf(buf, n, "operator forces SAFE");
    else if (in == IN_FORCE_OFF) snprintf(buf, n, "operator releases");
    else snprintf(buf, n, "AI restarted");
}

static int classify(const double s[BS_NX], double u)
{
    if (isnan(u)) return U_NAN;
    if (isinf(u)) return U_INF;
    if (fabs(u) > SAFE.plant.u_max) return U_RANGE;
    double s1[BS_NX];
    memcpy(s1, s, sizeof s1);
    bs_plant_step(&SAFE.plant, s1, u, BS_DT);
    if (!bs_safe_in_envelope(&SAFE, s1)) return U_OUT;
    if (bs_safe_lyap_motion(&SAFE, s1) > CFG.canary_env_frac * SAFE.c) return U_MID;
    return U_BAND;
}

/* Find a concrete state and action for every class: walk states outward
 * along a few directions and try actions across the motor range. */
static int find_witnesses(void)
{
    int found[N_UCLASS] = { 0 };
    const double dirs[][BS_NX] = {
        { 0, 0, 1, 0 }, { 0, 0, 0, 1 }, { 0, 1, 0, 0 }, { 0, 1, 1, 1 }, { 0, -1, 0.5, -2 },
    };
    for (size_t d = 0; d < sizeof dirs / sizeof dirs[0]; d++) {
        double base = bs_safe_lyap(&SAFE, dirs[d]);
        if (!(base > 0)) continue;
        for (int k = 0; k <= 1000; k++) {
            double frac = k / 1000.0;          /* fraction of the envelope level */
            double a = sqrt(frac * SAFE.c / base), s[BS_NX];
            for (int i = 0; i < BS_NX; i++) s[i] = a * dirs[d][i];
            if (!bs_safe_in_envelope(&SAFE, s)) continue;
            for (int j = -200; j <= 200; j++) {
                double u = SAFE.plant.u_max * j / 200.0;
                int c = classify(s, u);
                if (!found[c]) { found[c] = 1; memcpy(S_OF[c], s, sizeof s); U_OF[c] = u; }
            }
        }
    }
    const double zero[BS_NX] = { 0 };
    memcpy(S_OF[U_RANGE], zero, sizeof zero); U_OF[U_RANGE] = SAFE.plant.u_max * 1.0001;
    memcpy(S_OF[U_NAN], zero, sizeof zero);   U_OF[U_NAN] = NAN;
    memcpy(S_OF[U_INF], zero, sizeof zero);   U_OF[U_INF] = -INFINITY;
    for (int c = 0; c < N_UCLASS; c++) {
        found[c] = classify(S_OF[c], U_OF[c]) == c;
        if (!found[c]) { fprintf(stderr, "no witness for %s\n", UCLASS_NAME[c]); return -1; }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* state: the guard's decision-relevant fields plus the monitor          */

typedef struct {
    /* guard */
    uint8_t mode, forced, clean, late_run, phase, stable, cand, revoked;  /* revoked: bitmask */
    uint8_t prob_left, cand_on_time, cand_misses;
    /* monitor */
    uint8_t m_ok_run, m_late, m_cand_ok, m_cand_bad, m_revoked;  /* m_revoked: bitmask */
} st_t;

static unsigned cap_clean, cap_late, cap_miss, cap_candok;

static unsigned umin(unsigned a, unsigned b) { return a < b ? a : b; }

static uint64_t pack(const st_t *s)
{
    /* field widths in bits, in struct order; 48 bits in all */
    static const uint8_t W[] = { 1, 1, 4, 4, 1, 2, 2, 4, 4, 1, 4,  4, 4, 5, 1, 4 };
    const uint8_t *f = &s->mode;
    uint64_t k = 0;
    for (size_t i = 0; i < sizeof W; i++) k = k << W[i] | (f[i] & ((1u << W[i]) - 1u));
    return k;
}

static void from_guard(st_t *s, const bs_guard_t *g)
{
    s->mode = (uint8_t)g->mode;
    s->forced = (uint8_t)g->forced_safe;
    s->clean = (uint8_t)umin(g->clean, cap_clean);
    s->late_run = (uint8_t)umin(g->late_run, cap_late);
    s->phase = (uint8_t)g->phase;
    s->stable = (uint8_t)g->stable_id;
    s->cand = (uint8_t)g->candidate_id;
    s->revoked = 0;
    for (int i = 0; i < BS_REVOKED_MAX; i++)
        if (g->revoked[i]) s->revoked |= (uint8_t)(1u << g->revoked[i]);
    s->prob_left = (uint8_t)g->probation_left;
    s->cand_on_time = (uint8_t)g->cand_on_time;
    s->cand_misses = (uint8_t)umin(g->cand_misses, cap_miss);
}

static void to_guard(bs_guard_t *g, const st_t *s)
{
    g->mode = (bs_mode_t)s->mode;
    g->forced_safe = s->forced;
    g->clean = s->clean;
    g->late_run = s->late_run;
    g->phase = (bs_model_phase_t)s->phase;
    g->stable_id = s->stable;
    g->candidate_id = s->cand;
    memset(g->revoked, 0, sizeof g->revoked);
    g->revoked_next = 0;
    for (unsigned m = 1; m <= N_MODELS; m++)
        if (s->revoked >> m & 1u) g->revoked[g->revoked_next++] = m;
    g->probation_left = s->prob_left;
    g->cand_on_time = s->cand_on_time;
    g->cand_misses = s->cand_misses;
}

/* ------------------------------------------------------------------ */
/* one transition + the properties                                       */

static char why[256];

#define FAIL(...) do { snprintf(why, sizeof why, __VA_ARGS__); return -1; } while (0)

/* Apply input `in` to guard g (whose fields match *s), check the
 * properties, and write the successor to *out. 0 = ok, -1 = violation. */
static int step(bs_guard_t *g, const st_t *s, int in, st_t *out, bs_decision_t *dout)
{
    st_t n = *s;
    if (in >= IN_CANARY0) {
        if (in < IN_FORCE_ON) {
            unsigned m = (unsigned)(in - IN_CANARY0 + 1);
            unsigned was_phase = g->phase, was_cand = g->candidate_id;
            bs_guard_begin_canary(g, 0, m);
            if (m != s->stable) {
                n.m_cand_ok = 0;
                n.m_cand_bad = 0;
                n.m_revoked &= (uint8_t)~(1u << m);
            }
            (void)was_phase; (void)was_cand;
        } else if (in == IN_FORCE_ON) {
            bs_guard_force_safe(g, 1, 0);
        } else if (in == IN_FORCE_OFF) {
            bs_guard_force_safe(g, 0, 0);
        } else {
            bs_guard_doer_restarted(g, 0);
            n.m_late = 0;
        }
        if (dout) memset(dout, 0, sizeof *dout);
    } else {
        bs_proposal_t p = { 0 };
        const double *x = S_OF[U_BAND];
        int cls = -1;
        unsigned model = 0;
        if (in == IN_DEAD) {
            p.alive = 0;
        } else if (in == IN_LATE) {
            p.alive = 1;
        } else {
            int k = in - IN_ANS0;
            cls = k % N_UCLASS;
            model = (unsigned)(k / N_UCLASS + 1);
            x = S_OF[cls];
            p.alive = 1; p.on_time = 1; p.u = U_OF[cls]; p.model_id = model; p.latency_us = 5;
        }
        const int was_canary = s->phase == BS_MODEL_CANARY;
        const unsigned was_cand = s->cand;
        const int was_forced = s->forced;

        bs_decision_t d = bs_guard_decide(g, 0, x, &p);
        if (dout) *dout = d;

        /* independent judgement of this tick */
        const int answered = cls >= 0;
        const int band_req = answered && was_canary && model == was_cand;
        const int ok_action = answered && (cls == U_BAND || (cls == U_MID && !band_req));
        const int m_revoked_ans = answered && (s->m_revoked >> model & 1u);
        const int refused_model = answered && ((s->revoked >> model & 1u) ||
            (was_canary && model != was_cand && model != s->stable));
        const int clean_tick = ok_action && !was_forced && !refused_model;

        /* S1 */
        if (!isfinite(d.u) || fabs(d.u) > SAFE.plant.u_max) FAIL("S1: motor command %g", d.u);
        if (d.mode == BS_MODE_AI) {
            /* S2, S3 */
            if (!answered) FAIL("S2: AI in control on a tick with no answer");
            if (d.u != p.u && !(isnan(d.u) && isnan(p.u))) FAIL("S2: AI mode but motor got %g, AI said %g", d.u, p.u);
            if (cls == U_OUT || cls == U_RANGE || cls == U_NAN || cls == U_INF)
                FAIL("S2: %s action reached the motor", UCLASS_NAME[cls]);
            if (was_forced) FAIL("S2: AI in control while operator forced SAFE");
            if (cls == U_MID && band_req) FAIL("S3: model on probation left the probation band and kept control");
            /* S8 */
            if (m_revoked_ans && !(g->phase == BS_MODEL_CANARY && g->candidate_id == model))
                FAIL("S8: rolled-back model %u controls the robot as a trusted model", model);
        } else {
            /* S4 */
            if (d.u != bs_safe_action(&SAFE, x)) FAIL("S4: SAFE mode but motor did not get the safe action");
        }
        /* S5 */
        n.m_ok_run = clean_tick ? (uint8_t)umin(s->m_ok_run + 1u, cap_clean) : 0;
        if (d.mode == BS_MODE_AI && s->mode != BS_MODE_AI && n.m_ok_run < CFG.recover_cycles)
            FAIL("S5: AI regained control after %u clean answers (need %u)", n.m_ok_run, CFG.recover_cycles);
        /* S6 */
        n.m_late = in == IN_LATE ? (uint8_t)umin(s->m_late + 1u, cap_late) : 0;
        int want_kill = in == IN_LATE && s->m_late + 1u == CFG.hang_cycles;
        if (!!(d.actions & BS_ACT_KILL) != want_kill)
            FAIL("S6: kill=%d after %u late ticks in a row", !!(d.actions & BS_ACT_KILL), s->m_late + 1u);
        /* S7: which model is on probation this tick, per the spec: the one
         * the operator loaded, or a model nobody installed that just answered */
        unsigned cand_eff = was_canary ? was_cand : 0;
        if (!was_canary && answered && model != s->stable && !refused_model) {
            cand_eff = model;
            n.m_cand_ok = 0;
            n.m_cand_bad = 0;
        }
        if (cand_eff && answered && model == cand_eff) {
            if (ok_action) n.m_cand_ok = (uint8_t)umin(n.m_cand_ok + 1u, cap_candok);
            else n.m_cand_bad = 1;
        }
        if (cand_eff && in == IN_DEAD) n.m_cand_bad = 1;
        if (d.actions & BS_ACT_PROMOTE) {
            if (!cand_eff) FAIL("S7: promotion with no model on probation");
            if (n.m_cand_ok != CFG.probation_cycles)
                FAIL("S7: promoted after %u clean answers (need %u)", n.m_cand_ok, CFG.probation_cycles);
            if (n.m_cand_bad) FAIL("S7: promoted a model that misbehaved on probation");
            n.m_revoked &= (uint8_t)~(1u << cand_eff);   /* earned it again */
        }
        if (d.actions & BS_ACT_ROLLBACK) {
            if (!cand_eff) FAIL("rollback with no model on probation");
            n.m_revoked |= (uint8_t)(1u << cand_eff);
        }
        if (d.actions & (BS_ACT_ROLLBACK | BS_ACT_PROMOTE)) { n.m_cand_ok = 0; n.m_cand_bad = 0; }
        if (!cand_eff) { n.m_cand_ok = 0; n.m_cand_bad = 0; }
    }

    /* S9 */
    if ((g->phase == BS_MODEL_CANARY) != (g->candidate_id != 0)) FAIL("S9: phase/candidate mismatch");
    if (g->phase == BS_MODEL_CANARY && g->candidate_id == g->stable_id) FAIL("S9: candidate == stable");
    if (g->phase == BS_MODEL_CANARY &&
        (g->probation_left < 1 || g->probation_left > CFG.probation_cycles)) FAIL("S9: probation counter %u", g->probation_left);
    if (g->stable_id == 0) FAIL("S9: no stable model");

    st_t gpart;
    from_guard(&gpart, g);
    memcpy(&n, &gpart, offsetof(st_t, m_ok_run));
    *out = n;
    return 0;
}

/* ------------------------------------------------------------------ */
/* breadth-first search                                                  */

typedef struct { uint64_t key; int32_t idx; } slot_t;
static slot_t *table;
static size_t table_mask;
static st_t *states;
static int32_t *parent;
static uint8_t *via;
static size_t n_states, cap_states;

static int lookup_or_add(const st_t *s, int32_t par, int in)
{
    uint64_t k = pack(s);
    size_t h = (size_t)(k * 0x9E3779B97F4A7C15ull) & table_mask;
    for (;;) {
        if (table[h].idx < 0) break;
        if (table[h].key == k) return 0;
        h = (h + 1) & table_mask;
    }
    if (n_states == cap_states) {
        cap_states *= 2;
        states = realloc(states, cap_states * sizeof *states);
        parent = realloc(parent, cap_states * sizeof *parent);
        via = realloc(via, cap_states * sizeof *via);
        if (!states || !parent || !via) { fprintf(stderr, "out of memory\n"); exit(1); }
    }
    table[h].key = k;
    table[h].idx = (int32_t)n_states;
    states[n_states] = *s;
    parent[n_states] = par;
    via[n_states] = (uint8_t)in;
    n_states++;
    if (n_states * 2 > table_mask) { fprintf(stderr, "state table full\n"); exit(1); }
    return 1;
}

static void print_trace(int32_t idx, int last_in)
{
    int seq[4096], n = 0;
    for (int32_t i = idx; i > 0 && n < 4095; i = parent[i]) seq[n++] = via[i];
    char buf[96];
    printf("counterexample (%d inputs from start):\n", n + 1);
    for (int i = n - 1; i >= 0; i--) { input_name(seq[i], buf, sizeof buf); printf("  %s\n", buf); }
    input_name(last_in, buf, sizeof buf);
    printf("  %s   <-- %s\n", buf, why);
}

/* The capping must not change behaviour: drive an uncapped guard with random
 * inputs and check that a capped copy rebuilt from its abstract state makes
 * the same decision every tick. */
static int check_abstraction(bs_guard_t *full, bs_guard_t *abs_g, long steps)
{
    st_t s = { 0 };
    bs_guard_init(full, &CFG, &SAFE, 1);
    from_guard(&s, full);
    uint64_t r = 88172645463325252ull;
    for (long t = 0; t < steps; t++) {
        r ^= r << 13; r ^= r >> 7; r ^= r << 17;
        int in = (int)(r % N_INPUTS);
        /* long runs of the same input reach the counters' caps */
        if ((r >> 32) % 4 == 0) in = (r >> 40) % 2 ? IN_LATE : IN_ANS0 + U_BAND;
        st_t a = s, out_full, out_abs;
        bs_decision_t df, da;
        to_guard(abs_g, &a);
        if (step(full, &s, in, &out_full, &df) != 0 || step(abs_g, &a, in, &out_abs, &da) != 0) {
            printf("abstraction check hit a violation: %s\n", why);
            return -1;
        }
        int same_u = df.u == da.u || (isnan(df.u) && isnan(da.u));
        if (!same_u || df.mode != da.mode || df.reason != da.reason ||
            df.actions != da.actions || pack(&out_full) != pack(&out_abs)) {
            char buf[96];
            input_name(in, buf, sizeof buf);
            printf("abstraction check FAILED at step %ld (%s): u %g/%g mode %d/%d reason %d/%d "
                   "actions %u/%u\n", t, buf, df.u, da.u, df.mode, da.mode, df.reason, da.reason,
                   df.actions, da.actions);
            const uint8_t *f = &out_full.mode, *a2 = &out_abs.mode;
            for (size_t i = 0; i < sizeof out_full; i++)
                if (f[i] != a2[i]) printf("  field %zu: %u vs %u\n", i, f[i], a2[i]);
            return -1;
        }
        s = out_full;
    }
    return 0;
}

int main(int argc, char **argv)
{
    CFG = BS_GUARD_DEFAULT;
    CFG.recover_cycles = 3;
    CFG.probation_cycles = 4;
    CFG.hang_cycles = 4;
    CFG.canary_late_limit = 2;
    CFG.canary_miss_budget = 3;
    for (int i = 1; i + 1 < argc; i += 2) {
        unsigned v = (unsigned)atoi(argv[i + 1]);
        if (!strcmp(argv[i], "-R")) CFG.recover_cycles = v;
        else if (!strcmp(argv[i], "-P")) CFG.probation_cycles = v;
        else if (!strcmp(argv[i], "-H")) CFG.hang_cycles = v;
        else if (!strcmp(argv[i], "-L")) CFG.canary_late_limit = v;
        else if (!strcmp(argv[i], "-B")) CFG.canary_miss_budget = v;
        else { fprintf(stderr, "usage: bs_verify [-R n] [-P n] [-H n] [-L n] [-B n]\n"); return 2; }
    }
    if (CFG.recover_cycles < 1 || CFG.recover_cycles > 15 || CFG.probation_cycles < 1 ||
        CFG.probation_cycles > 15 || CFG.hang_cycles < 1 || CFG.hang_cycles > 14 ||
        CFG.canary_late_limit > CFG.hang_cycles || CFG.canary_miss_budget > 14) {
        fprintf(stderr, "bs_verify: parameters must be 1..15 (late limit <= hang)\n");
        return 2;
    }
    cap_clean = CFG.recover_cycles;
    cap_late = CFG.hang_cycles + 1;
    cap_miss = CFG.canary_miss_budget + 1;
    cap_candok = CFG.probation_cycles + 1;

    if (bs_safe_init(&SAFE, &BS_PLANT_DEFAULT, &BS_SAFE_DEFAULT) != 0 || find_witnesses() != 0) return 1;
    printf("guard config: recover %u, probation %u, hang %u, probation late limit %u, miss budget %u\n",
           CFG.recover_cycles, CFG.probation_cycles, CFG.hang_cycles,
           CFG.canary_late_limit, CFG.canary_miss_budget);
    printf("action classes (state |V/c|, action):");
    for (int c = 0; c < N_UCLASS; c++)
        printf(" %s (%.2f, %g)", UCLASS_NAME[c], bs_safe_lyap(&SAFE, S_OF[c]) / SAFE.c, U_OF[c]);
    printf("\n%d inputs per tick\n", N_INPUTS);

    static bs_guard_t g, full;
    bs_guard_init(&g, &CFG, &SAFE, 1);

    table_mask = (1u << 24) - 1;
    table = malloc((table_mask + 1) * sizeof *table);
    cap_states = 1u << 16;
    states = malloc(cap_states * sizeof *states);
    parent = malloc(cap_states * sizeof *parent);
    via = malloc(cap_states * sizeof *via);
    if (!table || !states || !parent || !via) { fprintf(stderr, "out of memory\n"); return 1; }
    for (size_t i = 0; i <= table_mask; i++) table[i].idx = -1;

    st_t s0 = { 0 };
    from_guard(&s0, &g);
    lookup_or_add(&s0, -1, 0);

    uint64_t transitions = 0;
    unsigned depth = 0;
    size_t level_end = 1;
    for (size_t i = 0; i < n_states; i++) {
        if (i == level_end) { depth++; level_end = n_states; }
        for (int in = 0; in < N_INPUTS; in++) {
            st_t next;
            to_guard(&g, &states[i]);
            if (step(&g, &states[i], in, &next, NULL) != 0) {
                printf("VIOLATION after exploring %zu states\n", n_states);
                print_trace((int32_t)i, in);
                return 1;
            }
            transitions++;
            lookup_or_add(&next, (int32_t)i, in);
        }
    }
    printf("explored %zu reachable states, %llu transitions, depth %u: all properties hold (S1-S9)\n",
           n_states, (unsigned long long)transitions, depth);

    const long walk = 2000000;
    if (check_abstraction(&full, &g, walk) != 0) return 1;
    printf("abstraction check: %ld random ticks, capped and uncapped guards decided identically\n", walk);
    return 0;
}
