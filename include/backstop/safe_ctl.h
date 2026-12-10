/*
 * The trusted safe controller and the recoverable envelope.
 *
 * Position x does not enter the dynamics, so the safe controller regulates
 * the reduced state z = [x_dot, theta, theta_dot] to zero: stand up and stop.
 * It is a discrete LQR computed at start-up from the plant model.
 *
 * The envelope is the Lyapunov sublevel set  E = { z : z' P z <= c }  with
 * c chosen so that |K z| <= u_max everywhere in E. Inside E the LQR never
 * saturates and V = z' P z decreases, so E is invariant under the safe
 * controller (for the linearised plant): any state the guard admits can be
 * recovered. A track limit on x is checked separately.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_SAFE_CTL_H
#define BACKSTOP_SAFE_CTL_H

#include "backstop/plant_model.h"

#define BS_NZ 3

typedef struct {
    double q[BS_NZ];    /* diagonal state weights for [xd, th, thd] */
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

/* 1 if s is inside the recoverable envelope (ellipse and track limit). */
int    bs_safe_in_envelope(const bs_safe_t *sc, const double s[BS_NX]);

/* Half-width of the envelope along state axis i (1..3) of z, for display. */
double bs_safe_envelope_extent(const bs_safe_t *sc, int zi);

#endif
