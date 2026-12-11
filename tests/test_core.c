/*
 * Host unit tests for the portable core. Run from the repo root (needs
 * models/). `make test`
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "backstop/guard_core.h"
#include "backstop/mlp.h"
#include "backstop/plant_model.h"
#include "backstop/policy.h"
#include "backstop/report.h"
#include "backstop/safe_ctl.h"
#include "backstop/sim.h"
#include "backstop/ed25519.h"
#include "backstop/signing.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond) do { checks++; if (!(cond)) { failures++; \
    fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static bs_safe_t SAFE;
static const double S0[BS_NX] = { 0, 0, 0, 0 };

static bs_proposal_t good(double u, uint32_t id)
{
    bs_proposal_t p = { .alive = 1, .on_time = 1, .u = u, .model_id = id,
                        .latency_us = 10 };
    return p;
}

static void test_safe_controller(void)
{
    puts("safe controller and envelope");
    CHECK(SAFE.c > 0);
    CHECK(SAFE.K[2] < 0);   /* lean +theta -> push +x (u = -K z) */
    CHECK(bs_safe_in_envelope(&SAFE, S0));

    double far[BS_NX] = { 0, 0, 1.0, 0 };
    CHECK(!bs_safe_in_envelope(&SAFE, far));
    double off_track[BS_NX] = { SAFE.cfg.x_limit + 0.1, 0, 0, 0 };
    CHECK(!bs_safe_in_envelope(&SAFE, off_track));
    double nan_state[BS_NX] = { 0, NAN, 0, 0 };
    CHECK(!bs_safe_in_envelope(&SAFE, nan_state));

    /* Invariance on the nonlinear plant from boundary states, in all four
     * dimensions: the safe controller never leaves the envelope, never runs
     * off the track, and brings the robot to rest in the middle. */
    srand(42);
    int escaped = 0, off_end = 0, unrecovered = 0;
    for (int n = 0; n < 300; n++) {
        double s[BS_NX] = { 0 };
        for (int i = 0; i < BS_NX; i++) s[i] = rand() / (double)RAND_MAX * 2 - 1;
        double k = sqrt(SAFE.c * 0.999 / bs_safe_lyap(&SAFE, s));
        for (int i = 0; i < BS_NX; i++) s[i] *= k;
        for (int t = 0; t < 30000; t++) {
            bs_plant_step(&BS_PLANT_DEFAULT, s, bs_safe_action(&SAFE, s), BS_DT);
            if (bs_safe_lyap(&SAFE, s) > SAFE.c) escaped++;
            if (fabs(s[BS_IX]) > SAFE.cfg.x_limit) off_end++;
        }
        if (fabs(s[BS_ITH]) > 1e-3 || fabs(s[BS_IXD]) > 1e-2 || fabs(s[BS_IX]) > 0.05) unrecovered++;
    }
    CHECK(escaped == 0);
    CHECK(off_end == 0);
    CHECK(unrecovered == 0);
}

static void test_hysteresis(void)
{
    puts("guard: start SAFE, earn AI after recover_cycles, reset on failure");
    bs_guard_t g;
    bs_guard_init(&g, &BS_GUARD_DEFAULT, &SAFE, 1);
    CHECK(g.mode == BS_MODE_SAFE);

    bs_proposal_t p = good(0.5, 1);
    bs_decision_t d = { 0 };
    for (uint32_t k = 0; k + 1 < BS_GUARD_DEFAULT.recover_cycles; k++) {
        d = bs_guard_decide(&g, k, S0, &p);
        CHECK(d.mode == BS_MODE_SAFE);
    }
    CHECK(d.u == bs_safe_action(&SAFE, S0));
    d = bs_guard_decide(&g, 199, S0, &p);
    CHECK(d.mode == BS_MODE_AI);
    CHECK(d.u == 0.5);

    /* one bad tick drops to SAFE and restarts the count */
    bs_proposal_t bad = good(NAN, 1);
    d = bs_guard_decide(&g, 200, S0, &bad);
    CHECK(d.mode == BS_MODE_SAFE && d.reason == BS_R_RANGE);
    CHECK(isfinite(d.u));
    for (int k = 0; k < 150; k++) d = bs_guard_decide(&g, 201 + k, S0, &p);
    CHECK(d.mode == BS_MODE_SAFE);
    d = bs_guard_decide(&g, 351, S0, &bad);
    for (int k = 0; k < 199; k++) d = bs_guard_decide(&g, 352 + k, S0, &p);
    CHECK(d.mode == BS_MODE_SAFE);
    d = bs_guard_decide(&g, 551, S0, &p);
    CHECK(d.mode == BS_MODE_AI);
    CHECK(g.switches == 3);
}

static void test_reasons(void)
{
    puts("guard: each check produces its reason code");
    bs_guard_t g;
    bs_guard_init(&g, &BS_GUARD_DEFAULT, &SAFE, 1);

    bs_proposal_t dead = { .alive = 0 };
    CHECK(bs_guard_decide(&g, 0, S0, &dead).reason == BS_R_DEAD);

    bs_proposal_t late = { .alive = 1, .on_time = 0 };
    CHECK(bs_guard_decide(&g, 1, S0, &late).reason == BS_R_DEADLINE);

    bs_proposal_t p = good(INFINITY, 1);
    CHECK(bs_guard_decide(&g, 2, S0, &p).reason == BS_R_RANGE);
    p = good(SAFE.plant.u_max * 1.01, 1);
    CHECK(bs_guard_decide(&g, 3, S0, &p).reason == BS_R_RANGE);
    p = good(SAFE.plant.u_max, 1);          /* at the limit is allowed */
    CHECK(bs_guard_decide(&g, 4, S0, &p).reason == BS_R_OK);

    /* near the envelope edge leaning forward, pushing the wrong way */
    double edge[BS_NX] = { 0, 0, 0, 0 };
    edge[BS_ITH] = 0.98 * bs_safe_envelope_extent(&SAFE, BS_ITH);
    double u_bad = -SAFE.plant.u_max;
    p = good(u_bad, 1);
    CHECK(bs_guard_decide(&g, 5, edge, &p).reason == BS_R_ENVELOPE);
    /* and the safe action it substitutes is the LQR action */
    bs_decision_t d = bs_guard_decide(&g, 6, edge, &p);
    CHECK(d.u == bs_safe_action(&SAFE, edge));

    /* first failing check wins: dead beats everything */
    bs_proposal_t dead_nan = { .alive = 0, .on_time = 1, .u = NAN };
    CHECK(bs_guard_decide(&g, 7, S0, &dead_nan).reason == BS_R_DEAD);

    CHECK(g.reason_count[BS_R_ENVELOPE] == 2);
}

static void test_force_and_hang(void)
{
    puts("guard: forced SAFE and hang detection");
    bs_guard_t g;
    bs_guard_init(&g, &BS_GUARD_DEFAULT, &SAFE, 1);
    bs_proposal_t p = good(0.1, 1);
    bs_decision_t d;
    for (int k = 0; k < 300; k++) d = bs_guard_decide(&g, k, S0, &p);
    CHECK(d.mode == BS_MODE_AI);
    bs_guard_force_safe(&g, 1, 300);
    d = bs_guard_decide(&g, 300, S0, &p);
    CHECK(d.mode == BS_MODE_SAFE && d.reason == BS_R_FORCED);
    bs_guard_force_safe(&g, 0, 301);
    for (int k = 0; k < 200; k++) d = bs_guard_decide(&g, 301 + k, S0, &p);
    CHECK(d.mode == BS_MODE_AI);

    bs_proposal_t late = { .alive = 1, .on_time = 0 };
    int kills = 0;
    for (uint32_t k = 0; k < BS_GUARD_DEFAULT.hang_cycles; k++) {
        d = bs_guard_decide(&g, 600 + k, S0, &late);
        if (d.actions & BS_ACT_KILL) kills++;
    }
    CHECK(kills == 1);
    CHECK(d.actions & BS_ACT_KILL);     /* on exactly the hang_cycles-th */
}

static void test_canary(void)
{
    puts("guard: canary promote, rollback, revoked model refused");
    bs_guard_cfg_t cfg = BS_GUARD_DEFAULT;
    cfg.probation_cycles = 500;
    bs_guard_t g;
    bs_guard_init(&g, &cfg, &SAFE, 0xA);
    bs_proposal_t pa = good(0.1, 0xA), pb = good(0.2, 0xB), pc = good(0.3, 0xC);
    bs_decision_t d;
    uint64_t k = 0;
    for (; k < 300; k++) bs_guard_decide(&g, k, S0, &pa);

    bs_guard_begin_canary(&g, k, 0xB);
    CHECK(g.phase == BS_MODEL_CANARY);
    /* answers still from the old model do not count toward probation */
    d = bs_guard_decide(&g, k++, S0, &pa);
    CHECK(g.probation_left == 500);
    int promoted = 0;
    for (int i = 0; i < 500; i++) {
        d = bs_guard_decide(&g, k++, S0, &pb);
        if (d.actions & BS_ACT_PROMOTE) promoted = i + 1;
    }
    CHECK(promoted == 500);
    CHECK(g.stable_id == 0xB && g.phase == BS_MODEL_STABLE);

    bs_guard_begin_canary(&g, k, 0xC);
    for (int i = 0; i < 100; i++) bs_guard_decide(&g, k++, S0, &pc);
    bs_proposal_t bad = good(NAN, 0xC);
    d = bs_guard_decide(&g, k++, S0, &bad);
    CHECK(d.actions & BS_ACT_ROLLBACK);
    CHECK(g.stable_id == 0xB && g.revoked_id == 0xC);
    CHECK(g.rollbacks == 1);
    /* a stale answer from the revoked model is refused */
    d = bs_guard_decide(&g, k++, S0, &pc);
    CHECK(d.reason == BS_R_REVOKED && d.mode == BS_MODE_SAFE);

    /* Found by tools/bs_verify: two models rolled back, the second retried;
     * the first must stay refused, and no third model may drive while
     * another is on probation. */
    bs_guard_begin_canary(&g, k, 0xD);
    bs_proposal_t badd = good(NAN, 0xD);
    d = bs_guard_decide(&g, k++, S0, &badd);
    CHECK(d.actions & BS_ACT_ROLLBACK);
    bs_guard_begin_canary(&g, k, 0xD);              /* operator retries D */
    d = bs_guard_decide(&g, k++, S0, &pc);          /* C answers */
    CHECK(d.reason == BS_R_REVOKED && d.mode == BS_MODE_SAFE);
    bs_proposal_t pe = good(0.1, 0xE);              /* a model nobody loaded */
    d = bs_guard_decide(&g, k++, S0, &pe);
    CHECK(d.reason == BS_R_REVOKED && g.candidate_id == 0xD);
    bs_proposal_t pd = good(0.1, 0xD);
    d = bs_guard_decide(&g, k++, S0, &pd);
    CHECK(d.reason == BS_R_OK);

    /* candidate that never answers is rolled back on the first miss */
    bs_guard_t h;
    bs_guard_init(&h, &cfg, &SAFE, 0xA);
    bs_guard_begin_canary(&h, 0, 0xD);
    bs_proposal_t late = { .alive = 1, .on_time = 0 };
    d = bs_guard_decide(&h, 0, S0, &late);
    CHECK(d.actions & BS_ACT_ROLLBACK);

    /* a candidate gets a tighter envelope: the same action that is fine from
     * the stable model rolls the candidate back */
    double s[BS_NX] = { 0 };
    s[BS_ITH] = 0.1;
    double f0 = bs_safe_lyap(&SAFE, s) / SAFE.c;
    s[BS_ITH] = 0.1 * sqrt(0.6 / f0);           /* about 60% of the envelope */
    double u = bs_safe_action(&SAFE, s);
    bs_guard_t c;
    bs_guard_init(&c, &cfg, &SAFE, 0xA);
    bs_proposal_t ps = good(u, 0xA), pn = good(u, 0xE);
    d = bs_guard_decide(&c, 0, s, &ps);
    CHECK(d.reason == BS_R_OK);
    bs_guard_begin_canary(&c, 1, 0xE);
    d = bs_guard_decide(&c, 1, s, &pn);
    CHECK(d.reason == BS_R_ENVELOPE && (d.actions & BS_ACT_ROLLBACK));
    CHECK(c.stable_id == 0xA);
    /* deadline misses during probation, after the candidate has answered on time */
    {
        bs_guard_t m;
        bs_proposal_t ok = good(0.1, 0xE), miss = { .alive = 1, .on_time = 0 };
        /* an isolated miss is tolerated */
        bs_guard_init(&m, &cfg, &SAFE, 0xA);
        bs_guard_begin_canary(&m, 0, 0xE);
        bs_guard_decide(&m, 0, S0, &ok);
        d = bs_guard_decide(&m, 1, S0, &miss);
        CHECK(d.reason == BS_R_DEADLINE && !(d.actions & BS_ACT_ROLLBACK));
        CHECK(m.phase == BS_MODEL_CANARY);
        /* canary_late_limit in a row is not */
        int rb_at = 0;
        for (uint32_t i = 1; i < cfg.canary_late_limit && !rb_at; i++)
            if (bs_guard_decide(&m, 1 + i, S0, &miss).actions & BS_ACT_ROLLBACK) rb_at = (int)i + 1;
        CHECK(rb_at == (int)cfg.canary_late_limit);
        /* nor is a total above the budget, even when never consecutive */
        bs_guard_init(&m, &cfg, &SAFE, 0xA);
        bs_guard_begin_canary(&m, 0, 0xE);
        rb_at = 0;
        for (uint32_t i = 0; i < 2 * cfg.canary_miss_budget + 4 && !rb_at; i++) {
            bs_guard_decide(&m, 2 * i, S0, &ok);
            if (bs_guard_decide(&m, 2 * i + 1, S0, &miss).actions & BS_ACT_ROLLBACK) rb_at = (int)i + 1;
        }
        CHECK(rb_at == (int)cfg.canary_miss_budget + 1);
    }

    /* and with the limit disabled the candidate passes */
    bs_guard_cfg_t loose = cfg;
    loose.canary_env_frac = 1.0;
    bs_guard_init(&c, &loose, &SAFE, 0xA);
    bs_guard_begin_canary(&c, 0, 0xE);
    d = bs_guard_decide(&c, 0, s, &pn);
    CHECK(d.reason == BS_R_OK && !(d.actions & BS_ACT_ROLLBACK));
}

static void test_mlp(void)
{
    puts("mlp: load, validate, evaluate");
    bs_mlp_t a, b, c;
    char err[64];
    CHECK(bs_mlp_load(&a, "models/v2.bsnn", err, sizeof err) == 0);
    CHECK(bs_mlp_load(&b, "models/v4_heavy.bsnn", err, sizeof err) == 0);
    CHECK(bs_mlp_load(&c, "models/corrupt.bsnn", err, sizeof err) == -3);
    CHECK(strcmp(err, "crc mismatch") == 0);
    CHECK(bs_mlp_load(&c, "models/does-not-exist.bsnn", err, sizeof err) < 0);
    CHECK(a.id != b.id && a.id != 0);
    CHECK(b.n_params > 1000000);

    double maxdiff = 0;
    srand(3);
    for (int n = 0; n < 200; n++) {
        double s[BS_NX];
        for (int i = 0; i < BS_NX; i++) s[i] = (rand() / (double)RAND_MAX - 0.5) * 0.4;
        double f[BS_MLP_IN];
        bs_policy_features(s, (uint64_t)n * 37, f);
        double ua = bs_mlp_eval(&a, f), ub = bs_mlp_eval(&b, f);
        CHECK(isfinite(ua));
        if (fabs(ua - ub) > maxdiff) maxdiff = fabs(ua - ub);
    }
    CHECK(maxdiff < 1e-3);      /* heavy is the same function, just slower */

    /* truncated buffer is rejected, not read past */
    FILE *fp = fopen("models/v1.bsnn", "rb");
    unsigned char buf[8192];
    size_t n = fp ? fread(buf, 1, sizeof buf, fp) : 0;
    if (fp) fclose(fp);
    CHECK(n > 100);
    CHECK(bs_mlp_parse(&c, buf, n / 2, err, sizeof err) < 0);
    bs_mlp_free(&a);
    bs_mlp_free(&b);
}

static void test_hist(void)
{
    puts("stats: histogram");
    bs_hist_t h;
    bs_hist_init(&h, 0, 10);
    for (int i = 0; i < 100; i++) bs_hist_add(&h, i);
    bs_hist_add(&h, 1e9);
    bs_hist_add(&h, NAN);
    CHECK(h.count == 101 && h.over == 1);
    CHECK(bs_hist_quantile(&h, 0.5) == 60);    /* upper edge of [50,60) */
    char buf[64];
    int w = bs_hist_format(&h, "x", buf, sizeof buf);
    CHECK(w == (int)strlen(buf) && w < 64);
}

static void test_ctl_and_report(void)
{
    puts("report: ctl parsing and stats/events text");
    bs_ctl_t c;
    char why[96];
    CHECK(bs_ctl_parse("deadline 300", &c, why, sizeof why) == 0 &&
          c.kind == BS_CTL_DEADLINE && c.a == 300);
    CHECK(bs_ctl_parse("deadline 20", &c, why, sizeof why) == -1);
    CHECK(bs_ctl_parse("deadline", &c, why, sizeof why) == -1);
    CHECK(bs_ctl_parse("force safe", &c, why, sizeof why) == 0 && c.a == 1);
    CHECK(bs_ctl_parse("force auto", &c, why, sizeof why) == 0 && c.a == 0);
    CHECK(bs_ctl_parse("force maybe", &c, why, sizeof why) == -1);
    CHECK(bs_ctl_parse("fault nan 30", &c, why, sizeof why) == 0 &&
          c.a == BS_FAULT_NAN && c.b == 30);
    CHECK(bs_ctl_parse("fault crash", &c, why, sizeof why) == 0 && c.a == BS_FAULT_CRASH);
    CHECK(bs_ctl_parse("fault meteor", &c, why, sizeof why) == -1);
    CHECK(bs_ctl_parse("push -2.5\r\n", &c, why, sizeof why) == 0 && c.val == -2.5);
    CHECK(bs_ctl_parse("push nan", &c, why, sizeof why) == -1);
    CHECK(bs_ctl_parse("push 99", &c, why, sizeof why) == -1);
    CHECK(bs_ctl_parse("load models/v2.bsnn", &c, why, sizeof why) == 0 &&
          c.kind == BS_CTL_LOAD && c.a != 0);
    CHECK(bs_ctl_parse("load models/corrupt.bsnn", &c, why, sizeof why) == -1);
    CHECK(strstr(why, "crc") != NULL);
    CHECK(bs_ctl_parse("   ", &c, why, sizeof why) == 1);
    CHECK(bs_ctl_parse("# comment", &c, why, sizeof why) == 1);
    CHECK(bs_ctl_parse("reboot", &c, why, sizeof why) == -1);

    /* A snapshot from a short run formats into the documented keys. */
    static bs_sim_t sim;
    bs_sim_cfg_t cfg;
    bs_sim_default_cfg(&cfg);
    CHECK(bs_sim_init(&sim, &cfg) == 0);
    for (int i = 0; i < 400; i++) bs_sim_tick(&sim);
    bs_sim_apply(&sim, BS_SIM_NAN, 5, NULL);
    for (int i = 0; i < 10; i++) bs_sim_tick(&sim);
    static bs_snapshot_t v;
    bs_sim_snapshot(&sim, &v);
    static char buf[16384];
    size_t n = bs_report_stats(&v, buf, sizeof buf);
    CHECK(n > 500 && n == strlen(buf));
    const char *keys[] = { "platform host-sim\n", "\nmode SAFE\n", "\nstate x=",
                           "\nreasons OK=", " RANGE=5", "\nmodel phase=STABLE",
                           "\nai_latency_us count=", "\ntakeover_us_buckets " };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) CHECK(strstr(buf, keys[i]) != NULL);
    n = bs_report_events(&v, buf, sizeof buf);
    CHECK(strstr(buf, "mode AI->SAFE reason=RANGE") != NULL);
    /* truncation never overflows */
    char tiny[40];
    n = bs_report_stats(&v, tiny, sizeof tiny);
    CHECK(n < sizeof tiny && strlen(tiny) == n);
    bs_sim_free(&sim);
}

static void test_end_to_end(void)
{
    puts("sim: end-to-end fault campaign");
    static const bs_sim_step_t script[] = {
        {  3000, BS_SIM_NAN,   20, NULL },
        {  5000, BS_SIM_CRASH, 0,  NULL },
        {  7000, BS_SIM_HANG,  0,  NULL },
        {  9000, BS_SIM_LOAD,  0,  "models/corrupt.bsnn" },
        { 10000, BS_SIM_LOAD,  0,  "models/v3_nogyro.bsnn" },
        { 16000, BS_SIM_LOAD,  0,  "models/v4_heavy.bsnn" },
        { 18000, BS_SIM_LOAD,  0,  "models/v2.bsnn" },
    };
    bs_sim_cfg_t cfg;
    bs_sim_default_cfg(&cfg);
    cfg.ticks = 30000;                          /* v2 needs 10 s of probation */
    bs_sim_result_t r;
    CHECK(bs_sim_run(&cfg, script, 7, &r) == 0);
    CHECK(!r.m.fell);
    CHECK(r.m.outside_envelope == 0);
    CHECK(r.m.loads_refused == 1);
    CHECK(r.guard.rollbacks == 2);
    CHECK(r.guard.promotions == 1);
    CHECK(r.guard.kills == 1);
    CHECK(r.m.restarts == 2);
    CHECK(r.guard.reason_count[BS_R_RANGE] == 20);
    CHECK(r.guard.ai_ticks > r.guard.ticks * 8 / 10);
}

static void unhex(uint8_t *out, const char *hex)
{
    for (size_t i = 0; hex[2 * i]; i++) {
        unsigned v;
        sscanf(hex + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

static void test_signing(void)
{
    /* RFC 8032 section 7.1, test 1 (empty message). */
    uint8_t seed[32], pk_want[32], sig_want[64], pk[32], sk[64], sig[64];
    unhex(seed, "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60");
    unhex(pk_want, "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
    unhex(sig_want, "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555f"
                    "b8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b");
    bs_ed25519_keypair(pk, sk, seed);
    CHECK(!memcmp(pk, pk_want, 32));
    bs_ed25519_sign(sig, (const uint8_t *)"", 0, sk);
    CHECK(!memcmp(sig, sig_want, 64));
    CHECK(bs_ed25519_verify(sig, (const uint8_t *)"", 0, pk) == 0);

    /* Round trip, then every single-bit flip of message or signature fails. */
    const uint8_t msg[] = "backstop model v2";
    bs_ed25519_sign(sig, msg, sizeof msg, sk);
    CHECK(bs_ed25519_verify(sig, msg, sizeof msg, pk) == 0);
    int forged = 0;
    for (size_t i = 0; i < sizeof msg * 8; i++) {
        uint8_t m2[sizeof msg];
        memcpy(m2, msg, sizeof msg);
        m2[i / 8] ^= (uint8_t)(1u << (i % 8));
        forged += bs_ed25519_verify(sig, m2, sizeof msg, pk) == 0;
    }
    for (size_t i = 0; i < 64 * 8; i++) {
        uint8_t s2[64];
        memcpy(s2, sig, 64);
        s2[i / 8] ^= (uint8_t)(1u << (i % 8));
        forged += bs_ed25519_verify(s2, msg, sizeof msg, pk) == 0;
    }
    CHECK(forged == 0);

    /* Release models: genuine ones verify; the tampered one (weights edited,
     * CRC recomputed, v2's signature attached) passes the CRC and fails here. */
    uint8_t rel[32];
    char why[48];
    bs_mlp_t m;
    CHECK(bs_load_public_key("keys/release.pub", rel) == 0);
    CHECK(bs_model_verify("models/v2.bsnn", rel, why, sizeof why) == 0);
    CHECK(bs_mlp_load(&m, "models/tampered.bsnn", why, sizeof why) == 0);
    bs_mlp_free(&m);
    CHECK(bs_model_verify("models/tampered.bsnn", rel, why, sizeof why) != 0 &&
          !strcmp(why, "bad signature"));
    CHECK(bs_model_verify("models/corrupt.bsnn", rel, why, sizeof why) != 0 &&
          !strcmp(why, "not signed"));

    /* The control path enforces it once a release key is installed. */
    bs_ctl_t c;
    CHECK(bs_ctl_parse("load models/tampered.bsnn", &c, why, sizeof why) == 0);
    bs_set_trusted_key(rel);
    CHECK(bs_ctl_parse("load models/v2.bsnn", &c, why, sizeof why) == 0);
    CHECK(bs_ctl_parse("load models/tampered.bsnn", &c, why, sizeof why) == -1 &&
          strstr(why, "bad signature"));
    bs_set_trusted_key(NULL);
}

int main(void)
{
    if (bs_safe_init(&SAFE, &BS_PLANT_DEFAULT, &BS_SAFE_DEFAULT) != 0) {
        fprintf(stderr, "safe controller init failed\n");
        return 1;
    }
    test_safe_controller();
    test_hysteresis();
    test_reasons();
    test_force_and_hang();
    test_canary();
    test_mlp();
    test_hist();
    test_ctl_and_report();
    test_signing();
    test_end_to_end();
    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
