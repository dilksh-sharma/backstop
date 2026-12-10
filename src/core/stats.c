/* SPDX-License-Identifier: Apache-2.0 */
#include "backstop/stats.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

void bs_hist_init(bs_hist_t *h, double lo, double width)
{
    memset(h, 0, sizeof *h);
    h->lo = lo;
    h->width = width;
    h->min = INFINITY;
    h->max = -INFINITY;
}

void bs_hist_add(bs_hist_t *h, double v)
{
    if (!isfinite(v)) return;
    h->count++;
    h->sum += v;
    if (v < h->min) h->min = v;
    if (v > h->max) h->max = v;
    if (v < h->lo) { h->under++; return; }
    double idx = (v - h->lo) / h->width;
    if (idx >= BS_HIST_BUCKETS) { h->over++; return; }
    h->n[(int)idx]++;
}

double bs_hist_mean(const bs_hist_t *h)
{
    return h->count ? h->sum / (double)h->count : 0.0;
}

double bs_hist_quantile(const bs_hist_t *h, double q)
{
    if (!h->count) return 0.0;
    uint64_t target = (uint64_t)ceil(q * (double)h->count);
    if (target == 0) target = 1;
    /* Bucket upper edge, clamped to the observed range so a quantile never
     * reads above the max or below the min. */
    double v = h->max;
    uint64_t acc = h->under;
    if (acc >= target) {
        v = h->lo;
    } else {
        for (int i = 0; i < BS_HIST_BUCKETS; i++) {
            acc += h->n[i];
            if (acc >= target) { v = h->lo + h->width * (i + 1); break; }
        }
    }
    if (v > h->max) v = h->max;
    if (v < h->min) v = h->min;
    return v;
}

int bs_hist_format(const bs_hist_t *h, const char *name, char *buf, int len)
{
    int w = 0, r;
    if (len <= 0) return 0;
    r = snprintf(buf, (size_t)len,
                 "%s count=%llu min=%.1f mean=%.1f p50=%.1f p99=%.1f max=%.1f\n"
                 "%s_buckets lo=%.1f width=%.1f under=%llu over=%llu n=",
                 name, (unsigned long long)h->count,
                 h->count ? h->min : 0.0, bs_hist_mean(h),
                 bs_hist_quantile(h, 0.50), bs_hist_quantile(h, 0.99),
                 h->count ? h->max : 0.0,
                 name, h->lo, h->width,
                 (unsigned long long)h->under, (unsigned long long)h->over);
    if (r < 0) return 0;
    w = r < len ? r : len - 1;
    for (int i = 0; i < BS_HIST_BUCKETS && w < len - 1; i++) {
        r = snprintf(buf + w, (size_t)(len - w), "%s%llu", i ? "," : "",
                     (unsigned long long)h->n[i]);
        if (r < 0) break;
        w += r < len - w ? r : len - w - 1;
    }
    if (w < len - 1) { buf[w++] = '\n'; buf[w] = '\0'; }
    return w;
}
