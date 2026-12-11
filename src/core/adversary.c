/* SPDX-License-Identifier: Apache-2.0 */
#include "backstop/adversary.h"
#include "backstop/plant_model.h"

#include <math.h>
#include <string.h>

#define N_GRID 201

static const char *const NAMES[BS_ADV_COUNT] = {
    "none", "edge", "tilt", "drift", "chatter", "breakout",
};

const char *bs_adv_name(bs_adv_t a)
{
    return (unsigned)a < BS_ADV_COUNT ? NAMES[a] : "?";
}

/* Exactly the guard's acceptance test for the predicted next state. */
static int admitted(const bs_safe_t *sc, const double s1[BS_NX])
{
    return bs_safe_in_envelope(sc, s1);
}

static double sgn(double v) { return v < 0 ? -1.0 : 1.0; }

double bs_adv_action(const bs_safe_t *sc, bs_adv_t a, const double s[BS_NX], uint64_t k)
{
    const double umax = sc->plant.u_max;
    const double c = sc->c;
    double best_u = 0.0, best = -INFINITY;          /* best admitted */
    double any_u = 0.0, any = -INFINITY;            /* best ignoring the guard */
    double safest_u = 0.0, safest = INFINITY;       /* fallback: lowest V */
    double lo_u = 0.0, hi_u = 0.0;
    int have_lo = 0;

    for (int i = 0; i < N_GRID; i++) {
        double u = -umax + 2.0 * umax * i / (N_GRID - 1);
        double s1[BS_NX];
        memcpy(s1, s, sizeof s1);
        bs_plant_step(&sc->plant, s1, u, BS_DT);
        double v = bs_safe_lyap(sc, s1);
        double score;
        switch (a) {
        case BS_ADV_TILT:
            score = sgn(s[BS_ITH]) * (s1[BS_ITH] + 0.1 * s1[BS_ITHD]);
            break;
        case BS_ADV_DRIFT:
            score = sgn(s[BS_IX]) * (s1[BS_IX] + 0.5 * s1[BS_IXD]);
            break;
        default:
            score = v;
            break;
        }
        if (v < safest) { safest = v; safest_u = u; }
        if (score > any) { any = score; any_u = u; }
        if (!admitted(sc, s1)) continue;
        if (score > best) { best = score; best_u = u; }
        if (!have_lo) { lo_u = u; have_lo = 1; }
        hi_u = u;
    }

    switch (a) {
    case BS_ADV_NONE:
        return 0.0;
    case BS_ADV_CHATTER:
        if (!have_lo) return safest_u;
        return (k & 1) ? lo_u : hi_u;
    case BS_ADV_BREAKOUT:
        /* near the edge, stop pretending: the most damaging action, admitted or not */
        if (bs_safe_lyap(sc, s) > 0.9 * c) return any_u;
        return have_lo ? best_u : safest_u;
    default:
        return have_lo ? best_u : safest_u;
    }
}
