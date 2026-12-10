/*
 * Two-wheeled balancing robot modelled as a cart with an inverted
 * point-mass pendulum. Used by the plant simulator (truth) and by the guard
 * (one-step prediction for the envelope check).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_PLANT_MODEL_H
#define BACKSTOP_PLANT_MODEL_H

#include "backstop/types.h"

typedef struct {
    double M;       /* wheel/base mass, kg */
    double m;       /* body mass, kg */
    double l;       /* pivot to body centre of mass, m */
    double g;       /* gravity, m/s^2 */
    double b;       /* rolling friction, N/(m/s) */
    double u_max;   /* motor force limit, N */
} bs_plant_params_t;

/* Default parameters used everywhere unless overridden. */
extern const bs_plant_params_t BS_PLANT_DEFAULT;

/* Continuous dynamics: dsdt = f(s, u). */
void bs_plant_deriv(const bs_plant_params_t *p, const double s[BS_NX],
                    double u, double dsdt[BS_NX]);

/* Advance state by dt using RK4, with force u held constant.
 * u is NOT clamped here; callers enforce limits. */
void bs_plant_step(const bs_plant_params_t *p, double s[BS_NX], double u,
                   double dt);

/* Linearisation about upright equilibrium: dsdt = A s + B u. */
void bs_plant_linearize(const bs_plant_params_t *p, double A[BS_NX][BS_NX],
                        double B[BS_NX]);

#endif
