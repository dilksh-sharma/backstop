/*
 * Signed model updates. A model file <m>.bsnn is accepted only if <m>.bsnn.sig
 * holds a valid Ed25519 signature of its exact bytes under the release public
 * key the guard was started with (backstopd -K, bs_web --sim -K). Without a
 * trusted key, models are checked for format and CRC only.
 *
 * The CRC catches damage; the signature catches tampering. A model whose
 * weights were changed and whose CRC was recomputed passes the CRC check and
 * fails this one.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_SIGNING_H
#define BACKSTOP_SIGNING_H

#include <stddef.h>
#include <stdint.h>

/* Whole file into a malloc'd buffer (NULL if missing or larger than max). */
void *bs_read_file(const char *path, size_t max, size_t *len);

/* A raw 32-byte Ed25519 public key file. 0 on success. */
int  bs_load_public_key(const char *path, uint8_t pk[32]);

/* 0 if <path>.sig is a valid signature of <path> under pk; otherwise -1 and
 * a short reason ("not signed", "bad signature"). */
int  bs_model_verify(const char *path, const uint8_t pk[32], char *why, size_t whylen);

/* Process-wide release key used by bs_ctl_parse() for "load". NULL clears. */
void bs_set_trusted_key(const uint8_t pk[32]);
const uint8_t *bs_trusted_key(void);

#endif
