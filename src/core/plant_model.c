/* SPDX-License-Identifier: Apache-2.0 */
#include "backstop/plant_model.h"

#include <math.h>
#include <string.h>

const bs_plant_params_t BS_PLANT_DEFAULT = {
    .M = 0.6, .m = 1.0, .l = 0.3, .g = 9.81, .b = 0.1, .u_max = 10.0,
};

void bs_plant_deriv(const bs_plant_params_t *p, const double s[BS_NX],
                    double u, double dsdt[BS_NX])
{
    const double xd  = s[BS_IXD];
    const double th  = s[BS_ITH];
    const double thd = s[BS_ITHD];
    const double sn = sin(th), cs = cos(th);
    const double F = u - p->b * xd;

    /* (M+m) xdd + m l thdd cos - m l thd^2 sin = F
     *        xdd cos +   l thdd     - g sin     = 0            */
    const double xdd  = (F + p->m * p->l * thd * thd * sn - p->m * p->g * sn * cs)
                      / (p->M + p->m * sn * sn);
    const double thdd = (p->g * sn - xdd * cs) / p->l;

    dsdt[BS_IX]   = xd;
    dsdt[BS_IXD]  = xdd;
    dsdt[BS_ITH]  = thd;
    dsdt[BS_ITHD] = thdd;
}

void bs_plant_step(const bs_plant_params_t *p, double s[BS_NX], double u,
                   double dt)
{
    double k1[BS_NX], k2[BS_NX], k3[BS_NX], k4[BS_NX], t[BS_NX];
    int i;

    bs_plant_deriv(p, s, u, k1);
    for (i = 0; i < BS_NX; i++) t[i] = s[i] + 0.5 * dt * k1[i];
    bs_plant_deriv(p, t, u, k2);
    for (i = 0; i < BS_NX; i++) t[i] = s[i] + 0.5 * dt * k2[i];
    bs_plant_deriv(p, t, u, k3);
    for (i = 0; i < BS_NX; i++) t[i] = s[i] + dt * k3[i];
    bs_plant_deriv(p, t, u, k4);
    for (i = 0; i < BS_NX; i++)
        s[i] += dt / 6.0 * (k1[i] + 2.0 * k2[i] + 2.0 * k3[i] + k4[i]);
}

void bs_plant_linearize(const bs_plant_params_t *p, double A[BS_NX][BS_NX],
                        double B[BS_NX])
{
    memset(A, 0, sizeof(double) * BS_NX * BS_NX);
    /* xdd  = (u - b xd - m g th) / M
     * thdd = ((M+m) g th - u + b xd) / (M l)                        */
    A[BS_IX][BS_IXD]    = 1.0;
    A[BS_IXD][BS_IXD]   = -p->b / p->M;
    A[BS_IXD][BS_ITH]   = -p->m * p->g / p->M;
    A[BS_ITH][BS_ITHD]  = 1.0;
    A[BS_ITHD][BS_IXD]  = p->b / (p->M * p->l);
    A[BS_ITHD][BS_ITH]  = (p->M + p->m) * p->g / (p->M * p->l);

    B[BS_IX]   = 0.0;
    B[BS_IXD]  = 1.0 / p->M;
    B[BS_ITH]  = 0.0;
    B[BS_ITHD] = -1.0 / (p->M * p->l);
}
