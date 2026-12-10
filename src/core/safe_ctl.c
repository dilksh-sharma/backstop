/* SPDX-License-Identifier: Apache-2.0 */
#include "backstop/safe_ctl.h"

#include <math.h>
#include <string.h>

const bs_safe_cfg_t BS_SAFE_DEFAULT = {
    .q = { 1.0, 20.0, 1.0 },
    .r = 0.5,
    .margin = 0.9,
    .x_limit = 2.0,
};

#define N BS_NZ

static void z_of(const double s[BS_NX], double z[N])
{
    z[0] = s[BS_IXD];
    z[1] = s[BS_ITH];
    z[2] = s[BS_ITHD];
}

/* C = A * B for N x N */
static void mm(double C[N][N], double A[N][N], double B[N][N])
{
    double t[N][N];
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++) {
            double acc = 0.0;
            for (int k = 0; k < N; k++) acc += A[i][k] * B[k][j];
            t[i][j] = acc;
        }
    memcpy(C, t, sizeof t);
}

static int inv3(double R[N][N], double A[N][N])
{
    double det = A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1])
               - A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0])
               + A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
    if (!(fabs(det) > 1e-300)) return -1;
    double id = 1.0 / det;
    R[0][0] =  (A[1][1] * A[2][2] - A[1][2] * A[2][1]) * id;
    R[0][1] = -(A[0][1] * A[2][2] - A[0][2] * A[2][1]) * id;
    R[0][2] =  (A[0][1] * A[1][2] - A[0][2] * A[1][1]) * id;
    R[1][0] = -(A[1][0] * A[2][2] - A[1][2] * A[2][0]) * id;
    R[1][1] =  (A[0][0] * A[2][2] - A[0][2] * A[2][0]) * id;
    R[1][2] = -(A[0][0] * A[1][2] - A[0][2] * A[1][0]) * id;
    R[2][0] =  (A[1][0] * A[2][1] - A[1][1] * A[2][0]) * id;
    R[2][1] = -(A[0][0] * A[2][1] - A[0][1] * A[2][0]) * id;
    R[2][2] =  (A[0][0] * A[1][1] - A[0][1] * A[1][0]) * id;
    return 0;
}

/* Zero-order-hold discretisation by truncated series. dt is small relative
 * to the plant time constants, so 16 terms is far past double precision. */
static void discretize(double Ac[N][N], const double Bc[N], double dt,
                       double Ad[N][N], double Bd[N])
{
    double term[N][N], S[N][N];       /* term = (A dt)^k / k! */
    double Adt[N][N];
    memset(Ad, 0, sizeof(double) * N * N);
    memset(term, 0, sizeof term);
    memset(S, 0, sizeof S);
    for (int i = 0; i < N; i++) { Ad[i][i] = 1.0; term[i][i] = 1.0; }
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++) Adt[i][j] = Ac[i][j] * dt;

    /* S = sum_k (A dt)^k / (k+1)!  so that Bd = S * B * dt */
    for (int i = 0; i < N; i++) S[i][i] = 1.0;
    for (int k = 1; k < 16; k++) {
        mm(term, term, Adt);
        for (int i = 0; i < N; i++)
            for (int j = 0; j < N; j++) {
                term[i][j] /= (double)k;
                Ad[i][j] += term[i][j];
                S[i][j]  += term[i][j] / (double)(k + 1);
            }
    }
    for (int i = 0; i < N; i++) {
        double acc = 0.0;
        for (int j = 0; j < N; j++) acc += S[i][j] * Bc[j];
        Bd[i] = acc * dt;
    }
}

/* K = (r + B'PB)^-1 B'PA */
static void gain(double P[N][N], double A[N][N], const double B[N], double r,
                 double K[N])
{
    double PA[N][N], BtPB = 0.0;
    mm(PA, P, A);
    for (int i = 0; i < N; i++)
        for (int k = 0; k < N; k++) BtPB += B[i] * P[i][k] * B[k];
    for (int j = 0; j < N; j++) {
        double acc = 0.0;
        for (int k = 0; k < N; k++) acc += B[k] * PA[k][j];
        K[j] = acc / (r + BtPB);
    }
}

int bs_safe_init(bs_safe_t *sc, const bs_plant_params_t *p,
                 const bs_safe_cfg_t *cfg)
{
    double A4[BS_NX][BS_NX], B4[BS_NX];
    double Ac[N][N], Bc[N], A[N][N], B[N];

    memset(sc, 0, sizeof *sc);
    sc->plant = *p;
    sc->cfg = *cfg;

    bs_plant_linearize(p, A4, B4);
    /* Drop x (index 0): it never feeds back into the dynamics. */
    for (int i = 0; i < N; i++) {
        for (int j = 0; j < N; j++) Ac[i][j] = A4[i + 1][j + 1];
        Bc[i] = B4[i + 1];
    }
    discretize(Ac, Bc, BS_DT, A, B);

    /* Riccati iteration in Joseph form:
     *   K <- (R + B'PB)^-1 B'PA
     *   P <- Q + K'RK + (A-BK)' P (A-BK)
     * The textbook form  Q + A'PA - A'PB(R+B'PB)^-1 B'PA  cancels large
     * terms and diverges for this plant at 1 kHz; this form is a sum of
     * positive semidefinite terms and stays well conditioned. */
    double P[N][N], K[N];
    memset(P, 0, sizeof P);
    for (int i = 0; i < N; i++) P[i][i] = cfg->q[i];

    int it, converged = 0;
    for (it = 0; it < 2000000; it++) {
        gain(P, A, B, cfg->r, K);

        double Acl[N][N], PAcl[N][N], Pn[N][N];
        for (int i = 0; i < N; i++)
            for (int j = 0; j < N; j++) Acl[i][j] = A[i][j] - B[i] * K[j];
        mm(PAcl, P, Acl);

        double diff = 0.0, scale = 0.0;
        for (int i = 0; i < N; i++)
            for (int j = 0; j < N; j++) {
                double acc = 0.0;
                for (int k = 0; k < N; k++) acc += Acl[k][i] * PAcl[k][j];
                Pn[i][j] = (i == j ? cfg->q[i] : 0.0)
                         + K[i] * cfg->r * K[j] + acc;
            }
        for (int i = 0; i < N; i++)
            for (int j = 0; j < N; j++) {
                double v = 0.5 * (Pn[i][j] + Pn[j][i]);   /* keep symmetric */
                diff  += fabs(v - P[i][j]);
                scale += fabs(v);
                Pn[i][j] = v;
            }
        memcpy(P, Pn, sizeof P);
        if (!isfinite(scale)) break;
        if (diff <= 1e-12 * scale) { converged = 1; break; }
    }
    sc->dare_iters = it;
    if (!converged) return -1;

    gain(P, A, B, cfg->r, sc->K);
    memcpy(sc->P, P, sizeof P);

    /* Largest c with max_{z'Pz<=c} |Kz| <= margin*u_max:
     *   max |Kz| over the ellipse = sqrt(c * K P^-1 K')               */
    double Pi[N][N];
    if (inv3(Pi, P) != 0) return -1;
    double kpk = 0.0;
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++) kpk += sc->K[i] * Pi[i][j] * sc->K[j];
    double umax = cfg->margin * p->u_max;
    sc->c = umax * umax / kpk;
    return 0;
}

double bs_safe_action(const bs_safe_t *sc, const double s[BS_NX])
{
    double z[N], u = 0.0;
    z_of(s, z);
    for (int i = 0; i < N; i++) u -= sc->K[i] * z[i];
    if (u >  sc->plant.u_max) u =  sc->plant.u_max;
    if (u < -sc->plant.u_max) u = -sc->plant.u_max;
    return u;
}

double bs_safe_lyap(const bs_safe_t *sc, const double s[BS_NX])
{
    double z[N], v = 0.0;
    z_of(s, z);
    for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++) v += z[i] * sc->P[i][j] * z[j];
    return v;
}

int bs_safe_in_envelope(const bs_safe_t *sc, const double s[BS_NX])
{
    for (int i = 0; i < BS_NX; i++)
        if (!isfinite(s[i])) return 0;
    if (fabs(s[BS_IX]) > sc->cfg.x_limit) return 0;
    return bs_safe_lyap(sc, s) <= sc->c;
}

double bs_safe_envelope_extent(const bs_safe_t *sc, int zi)
{
    double Pi[N][N], P[N][N];
    if (zi < 0 || zi >= N) return 0.0;
    memcpy(P, sc->P, sizeof P);
    if (inv3(Pi, P) != 0) return 0.0;
    return sqrt(sc->c * Pi[zi][zi]);
}
