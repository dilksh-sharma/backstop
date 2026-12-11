/*
 * The trusted safe controller and the recoverable envelope.
 *
 * The safe controller regulates the full state z = [x, x_dot, theta,
 * theta_dot] to zero: stand up, stop, and return to the middle of the track.
 * It is a discrete LQR computed at start-up from the plant model.
 *
 * The envelope is the Lyapunov sublevel set  E = { z : z' P z <= c }  with
 * c chosen so that |K z| <= u_max everywhere in E AND |x| <= x_limit
 * everywhere in E. Inside E the LQR never saturates and V = z' P z
 * decreases, so E is invariant under the safe controller (for the
 * linearised plant): any state the guard admits can be recovered, and the
 * recovery never runs off the end of the track.
 *
 * (An earlier version regulated only [x_dot, theta, theta_dot] and checked
 * the track limit separately. The red team in tools/bs_campaign --redteam
 * showed why that is wrong: a malicious AI could build up speed toward the
 * end of the track while staying admissible, and the safe controller, which
 * only stopped the cart, could not stop it in time: 3.7 m on a 2 m track.)
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_SAFE_CTL_H
#define BACKSTOP_SAFE_CTL_H

#include "backstop/plant_model.h"

#define BS_NZ 4

typedef struct {
    double q[BS_NZ];    /* diagonal state weights for [x, xd, th, thd] */
    double r;           /* input weight */
    double margin;      /* fraction of u_max the envelope may use, (0,1] */
    double x_limit;     /* track half-length, m */
} bs_safe_cfg_t;

extern const bs_safe_cfg_t BS_SAFE_DEFAULT;

typedef struct {
    bs_plant_params_t plant;
    bs_safe_cfg_t cfg;
    double K[BS_NZ];            /* u = -K z */
    double P[BS_NZ][BS_NZ];     /* DARE solution */
    double c;                   /* envelope level */
    int    dare_iters;          /* iterations used, for diagnostics */
} bs_safe_t;

/* Returns 0 on success, -1 if the Riccati iteration did not converge. */
int    bs_safe_init(bs_safe_t *sc, const bs_plant_params_t *p,
                    const bs_safe_cfg_t *cfg);

/* Safe action for full state s, clamped to +/- u_max. */
double bs_safe_action(const bs_safe_t *sc, const double s[BS_NX]);

/* Lyapunov value V = z' P z for full state s. */
double bs_safe_lyap(const bs_safe_t *sc, const double s[BS_NX]);

/* V with the cart position set to zero: how hard the robot is moving and
 * leaning, regardless of where on the track it is. Used for the tighter
 * probation band, so a model is judged on how it balances, not on where
 * the mission takes it. */
double bs_safe_lyap_motion(const bs_safe_t *sc, const double s[BS_NX]);

/* 1 if s is inside the recoverable envelope (ellipse and track limit). */
int    bs_safe_in_envelope(const bs_safe_t *sc, const double s[BS_NX]);

/* Half-width of the envelope along state axis zi (0..3 = x, xd, th, thd). */
double bs_safe_envelope_extent(const bs_safe_t *sc, int zi);

#endif
