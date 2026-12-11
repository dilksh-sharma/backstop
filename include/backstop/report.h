/*
 * The text interface shared by every Backstop front end.
 *
 * backstopd serves these formats at /dev/backstop/{stats,events} and parses
 * ctl commands with bs_ctl_parse(); the host simulator produces the same
 * text, so the dashboard and scripts work against either.
 *
 * stats: one record per line, "key value" or "key k=v k=v ...".
 * events: one event per line, starting with its sequence number.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_REPORT_H
#define BACKSTOP_REPORT_H

#include <stddef.h>
#include <stdint.h>
#include "backstop/guard_core.h"
#include "backstop/proto.h"

typedef struct {
    const char *platform;       /* "qnx" or "host-sim" */
    bs_guard_t  g;
    uint64_t    tick;
    double      s[BS_NX];
    double      u;
    unsigned    deadline_us;
    bs_hist_t   interval_us, takeover_us;
    uint64_t    late_discarded;
    uint64_t    ticks_coalesced;    /* catch-up timer ticks merged into the open cycle */
    int         doer_pid;
    int         doer_connected;
    uint64_t    doer_spawns;
    char        stable_path[BS_MODEL_PATH_MAX];
    char        candidate_path[BS_MODEL_PATH_MAX];
    double      env_c, lyap;
    double      env_extent[3];  /* half-widths on xd, th, thd */
    double      x_limit, u_max;
    double      peak_frac, peak_th, peak_x;     /* worst since start / stats reset */
} bs_snapshot_t;

/* Fill the safe-controller derived fields (env_c, lyap, extents, limits). */
void   bs_snapshot_fill_safe(bs_snapshot_t *v, const bs_safe_t *sc);

size_t bs_report_stats(const bs_snapshot_t *v, char *buf, int cap);
size_t bs_report_events(const bs_snapshot_t *v, char *buf, int cap);

typedef enum {
    BS_CTL_DEADLINE, BS_CTL_FORCE, BS_CTL_FAULT, BS_CTL_PUSH, BS_CTL_LOAD,
    BS_CTL_RESET,
    BS_CTL_STATS_RESET,     /* zero the measurement counters and histograms */
} bs_ctl_kind_t;

typedef struct {
    bs_ctl_kind_t kind;
    double        val;          /* push */
    uint32_t      a, b;         /* deadline us | force on | fault kind, ticks | model id */
    char          path[BS_MODEL_PATH_MAX];
} bs_ctl_t;

/* Parse one command line. For "load", the model file is fully validated
 * (format, CRC, finite weights) and its id returned in a. Returns 0 on
 * success, 1 for a blank line, -1 with a reason in why. */
int bs_ctl_parse(const char *line, bs_ctl_t *out, char *why, size_t whylen);

extern const char bs_ctl_help[];

#endif
