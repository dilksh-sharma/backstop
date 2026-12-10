/* SPDX-License-Identifier: Apache-2.0 */
#include "backstop/signing.h"
#include "backstop/ed25519.h"
#include "backstop/mlp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t trusted[32];
static int have_trusted;

void bs_set_trusted_key(const uint8_t pk[32])
{
    have_trusted = pk != NULL;
    if (pk) memcpy(trusted, pk, 32);
}

const uint8_t *bs_trusted_key(void) { return have_trusted ? trusted : NULL; }

void *bs_read_file(const char *path, size_t max, size_t *len)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    void *buf = NULL;
    long n = -1;
    if (fseek(fp, 0, SEEK_END) == 0) n = ftell(fp);
    if (n >= 0 && (size_t)n <= max && fseek(fp, 0, SEEK_SET) == 0) {
        buf = malloc(n ? (size_t)n : 1);
        if (buf && fread(buf, 1, (size_t)n, fp) != (size_t)n) { free(buf); buf = NULL; }
    }
    fclose(fp);
    if (buf) *len = (size_t)n;
    return buf;
}

int bs_load_public_key(const char *path, uint8_t pk[32])
{
    size_t n;
    void *b = bs_read_file(path, 32, &n);
    if (!b) return -1;
    int ok = n == 32;
    if (ok) memcpy(pk, b, 32);
    free(b);
    return ok ? 0 : -1;
}

int bs_model_verify(const char *path, const uint8_t pk[32], char *why, size_t whylen)
{
    char sigpath[512];
    size_t n, sn;
    snprintf(sigpath, sizeof sigpath, "%s.sig", path);
    void *sig = bs_read_file(sigpath, BS_ED25519_SIG, &sn);
    if (!sig || sn != BS_ED25519_SIG) {
        free(sig);
        if (why) snprintf(why, whylen, "not signed");
        return -1;
    }
    void *m = bs_read_file(path, BS_MLP_MAX_BYTES, &n);
    if (!m) {
        free(sig);
        if (why) snprintf(why, whylen, "cannot read");
        return -1;
    }
    int rc = bs_ed25519_verify(sig, m, n, pk);
    free(sig);
    free(m);
    if (rc != 0 && why) snprintf(why, whylen, "bad signature");
    return rc;
}
