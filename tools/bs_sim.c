/*
 * bs_sim - run the Backstop loop on a host with the demo fault script.
 *   bs_sim [--csv trace.csv] [--measure] [--quiet]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "backstop/sim.h"

#include <stdio.h>
#include <string.h>

/* The demo story, one event every few seconds (ticks are milliseconds). */
static const bs_sim_step_t demo[] = {
    {  5000, BS_SIM_NAN,   50,   NULL },
    {  8000, BS_SIM_SLOW,  60,   NULL },          /* late, but not hung */
    { 11000, BS_SIM_CRASH, 0,    NULL },
    { 14000, BS_SIM_HANG,  0,    NULL },
    { 18000, BS_SIM_LOAD,  0,    "models/corrupt.bsnn" },
    { 20000, BS_SIM_LOAD,  0,    "models/v2.bsnn" },          /* promoted */
    { 26000, BS_SIM_LOAD,  0,    "models/v3_nogyro.bsnn" },   /* rolled back */
    { 31000, BS_SIM_LOAD,  0,    "models/v4_heavy.bsnn" },    /* rolled back */
    { 35000, BS_SIM_PUSH,  3.0,  NULL },
    { 38000, BS_SIM_FORCE, 1,    NULL },
    { 40000, BS_SIM_FORCE, 0,    NULL },
};

int main(int argc, char **argv)
{
    bs_sim_cfg_t cfg;
    bs_sim_result_t r;
    bs_sim_default_cfg(&cfg);
    cfg.ticks = 44000;
    cfg.log = stdout;
    FILE *csv = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--csv") && i + 1 < argc) {
            csv = fopen(argv[++i], "w");
            if (!csv) { perror("csv"); return 1; }
            cfg.csv = csv;
        } else if (!strcmp(argv[i], "--measure")) {
            cfg.measure_latency = 1;
        } else if (!strcmp(argv[i], "--quiet")) {
            cfg.log = NULL;
        } else {
            fprintf(stderr, "usage: %s [--csv file] [--measure] [--quiet]\n", argv[0]);
            return 2;
        }
    }

    int rc = bs_sim_run(&cfg, demo, (int)(sizeof demo / sizeof demo[0]), &r);
    if (csv) fclose(csv);
    if (rc != 0) { fprintf(stderr, "simulation failed (%d)\n", rc); return 1; }

    const bs_guard_t *g = &r.guard;
    printf("\n== summary over %llu ticks ==\n", (unsigned long long)g->ticks);
    printf("AI in control      %.1f%%\n", 100.0 * (double)g->ai_ticks / (double)g->ticks);
    for (int i = 0; i < BS_R_COUNT; i++)
        printf("  %-9s %llu\n", bs_reason_name((bs_reason_t)i),
               (unsigned long long)g->reason_count[i]);
    printf("mode switches      %llu\n", (unsigned long long)g->switches);
    printf("promotions         %llu\n", (unsigned long long)g->promotions);
    printf("rollbacks          %llu\n", (unsigned long long)g->rollbacks);
    printf("hang kills         %llu\n", (unsigned long long)g->kills);
    printf("restarts           %llu\n", (unsigned long long)r.m.restarts);
    printf("loads refused      %llu\n", (unsigned long long)r.m.loads_refused);
    printf("max |theta|        %.3f rad\n", r.m.max_abs_theta);
    printf("tracking rmse (AI) %.3f m\n", r.m.track_rmse_ai);
    printf("outside envelope   %llu ticks (%llu after pushes)\n",
           (unsigned long long)r.m.outside_envelope,
           (unsigned long long)r.m.outside_after_push);
    printf("fell over          %s\n", r.m.fell ? "YES" : "no");
    char buf[512];
    bs_hist_format(&g->ai_latency_us, "ai_latency_us", buf, sizeof buf);
    fputs(buf, stdout);
    return r.m.fell ? 1 : 0;
}
