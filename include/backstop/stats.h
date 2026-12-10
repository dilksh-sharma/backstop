/*
 * Fixed-bucket histogram for latency and jitter measurements.
 * No allocation; safe to update from the real-time loop.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_STATS_H
#define BACKSTOP_STATS_H

#include <stdint.h>

#define BS_HIST_BUCKETS 40

typedef struct {
    double   lo;                    /* lower edge of bucket 0 */
    double   width;                 /* bucket width */
    uint64_t n[BS_HIST_BUCKETS];
    uint64_t under, over;
    uint64_t count;
    double   min, max, sum;
} bs_hist_t;

void   bs_hist_init(bs_hist_t *h, double lo, double width);
void   bs_hist_add(bs_hist_t *h, double v);
double bs_hist_mean(const bs_hist_t *h);
/* Approximate quantile (0..1) from bucket upper edges. */
double bs_hist_quantile(const bs_hist_t *h, double q);
/* Write "name count=.. min=.. mean=.. p50=.. p99=.. max=.." plus a bucket
 * line. Returns bytes written (excluding NUL), truncating at len. */
int    bs_hist_format(const bs_hist_t *h, const char *name, char *buf, int len);

#endif
