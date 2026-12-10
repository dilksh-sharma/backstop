/* SPDX-License-Identifier: Apache-2.0 */
#include "backstop/mlp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint32_t bs_crc32(const void *data, size_t len)
{
    const uint8_t *p = data;
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static int fail(char *err, size_t errlen, int code, const char *msg)
{
    if (err && errlen) snprintf(err, errlen, "%s", msg);
    return code;
}

typedef struct { const uint8_t *p; size_t left; } rd_t;

static int rd_u32(rd_t *r, uint32_t *v)
{
    if (r->left < 4) return -1;
    *v = (uint32_t)r->p[0] | (uint32_t)r->p[1] << 8 |
         (uint32_t)r->p[2] << 16 | (uint32_t)r->p[3] << 24;
    r->p += 4; r->left -= 4;
    return 0;
}

static int rd_f32(rd_t *r, float *v)
{
    uint32_t u;
    if (rd_u32(r, &u)) return -1;
    memcpy(v, &u, 4);
    return 0;
}

int bs_mlp_parse(bs_mlp_t *m, const void *buf, size_t len,
                 char *err, size_t errlen)
{
    memset(m, 0, sizeof *m);
    if (len < 12 || len > BS_MLP_MAX_BYTES)
        return fail(err, errlen, -1, "bad size");
    if (memcmp(buf, "BSNN", 4) != 0)
        return fail(err, errlen, -2, "bad magic");

    uint32_t stored, crc = bs_crc32(buf, len - 4);
    rd_t tail = { (const uint8_t *)buf + len - 4, 4 };
    rd_u32(&tail, &stored);
    if (stored != crc) return fail(err, errlen, -3, "crc mismatch");

    rd_t r = { (const uint8_t *)buf + 4, len - 8 };
    uint32_t ver;
    if (rd_u32(&r, &ver) || ver != 1) return fail(err, errlen, -4, "bad version");
    if (rd_u32(&r, &m->n_layers) || m->n_layers < 1 ||
        m->n_layers > BS_MLP_MAX_LAYERS)
        return fail(err, errlen, -5, "bad layer count");

    uint32_t maxd = 0;
    for (uint32_t i = 0; i <= m->n_layers; i++) {
        if (rd_u32(&r, &m->dims[i]) || m->dims[i] < 1 ||
            m->dims[i] > BS_MLP_MAX_DIM)
            return fail(err, errlen, -6, "bad dims");
        if (m->dims[i] > maxd) maxd = m->dims[i];
    }
    if (m->dims[0] != BS_MLP_IN || m->dims[m->n_layers] != 1)
        return fail(err, errlen, -7, "wrong input/output size");
    for (uint32_t i = 0; i < m->n_layers; i++)
        if (rd_u32(&r, &m->act[i]) || m->act[i] > BS_ACT_RELU)
            return fail(err, errlen, -8, "bad activation");
    for (int i = 0; i < BS_MLP_IN; i++)
        if (rd_f32(&r, &m->in_scale[i]) || !isfinite(m->in_scale[i]))
            return fail(err, errlen, -9, "bad input scale");
    if (rd_f32(&r, &m->out_scale) || !isfinite(m->out_scale))
        return fail(err, errlen, -9, "bad output scale");

    size_t np = 0;
    for (uint32_t i = 0; i < m->n_layers; i++)
        np += (size_t)m->dims[i + 1] * (m->dims[i] + 1);
    if (r.left != np * 4) return fail(err, errlen, -10, "size/dims mismatch");

    m->n_params = np;
    m->mem = malloc((np + 2 * (size_t)maxd) * sizeof(float));
    if (!m->mem) return fail(err, errlen, -11, "out of memory");

    float *f = m->mem;
    for (uint32_t i = 0; i < m->n_layers; i++) {
        size_t nw = (size_t)m->dims[i + 1] * m->dims[i];
        m->W[i] = f; f += nw;
        m->b[i] = f; f += m->dims[i + 1];
    }
    m->scratch[0] = f; f += maxd;
    m->scratch[1] = f;

    f = m->mem;
    for (size_t k = 0; k < np; k++) {
        rd_f32(&r, &f[k]);
        if (!isfinite(f[k])) {
            bs_mlp_free(m);
            return fail(err, errlen, -12, "non-finite weight");
        }
    }
    m->id = crc;
    return 0;
}

int bs_mlp_load(bs_mlp_t *m, const char *path, char *err, size_t errlen)
{
    memset(m, 0, sizeof *m);
    FILE *fp = fopen(path, "rb");
    if (!fp) return fail(err, errlen, -20, "cannot open");
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return fail(err, errlen, -21, "seek"); }
    long n = ftell(fp);
    if (n <= 0 || (unsigned long)n > BS_MLP_MAX_BYTES) {
        fclose(fp);
        return fail(err, errlen, -1, "bad size");
    }
    rewind(fp);
    void *buf = malloc((size_t)n);
    if (!buf) { fclose(fp); return fail(err, errlen, -11, "out of memory"); }
    size_t got = fread(buf, 1, (size_t)n, fp);
    fclose(fp);
    if (got != (size_t)n) { free(buf); return fail(err, errlen, -22, "short read"); }
    int rc = bs_mlp_parse(m, buf, (size_t)n, err, errlen);
    free(buf);
    return rc;
}

void bs_mlp_free(bs_mlp_t *m)
{
    free(m->mem);
    memset(m, 0, sizeof *m);
}

double bs_mlp_eval(const bs_mlp_t *m, const double features[BS_MLP_IN])
{
    float *in = m->scratch[0], *out = m->scratch[1];
    for (int i = 0; i < BS_MLP_IN; i++)
        in[i] = (float)(features[i] * m->in_scale[i]);

    for (uint32_t l = 0; l < m->n_layers; l++) {
        const uint32_t ni = m->dims[l], no = m->dims[l + 1];
        const float *W = m->W[l], *b = m->b[l];
        for (uint32_t o = 0; o < no; o++) {
            float acc = b[o];
            const float *w = W + (size_t)o * ni;
            for (uint32_t i = 0; i < ni; i++) acc += w[i] * in[i];
            switch (m->act[l]) {
            case BS_ACT_TANH: acc = tanhf(acc); break;
            case BS_ACT_RELU: acc = acc > 0.0f ? acc : 0.0f; break;
            default: break;
            }
            out[o] = acc;
        }
        float *t = in; in = out; out = t;
    }
    return (double)in[0] * m->out_scale;
}
