/*
 * Ed25519 signatures (RFC 8032) and SHA-512 (FIPS 180-4), for signed model
 * updates. Portable C11, no dependencies, constant-time field arithmetic.
 *
 * The algorithms follow TweetNaCl (Bernstein, van Gastel, Janssen, Lange,
 * Schwabe, Smetsers; public domain). Constants are derived from their
 * definitions (tools/gen_crypto_consts.py) and the code is checked against
 * the RFC 8032 test vectors and an independent implementation in
 * tests/test_core.c and tools/check_ed25519.py.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_ED25519_H
#define BACKSTOP_ED25519_H

#include <stddef.h>
#include <stdint.h>

#define BS_ED25519_PK   32
#define BS_ED25519_SK   64      /* seed (32) || public key (32) */
#define BS_ED25519_SIG  64

void bs_sha512(const void *msg, size_t len, uint8_t out[64]);

/* Derive a key pair from a 32-byte random seed. */
void bs_ed25519_keypair(uint8_t pk[BS_ED25519_PK], uint8_t sk[BS_ED25519_SK],
                        const uint8_t seed[32]);

void bs_ed25519_sign(uint8_t sig[BS_ED25519_SIG], const void *msg, size_t len,
                     const uint8_t sk[BS_ED25519_SK]);

/* 0 if sig is a valid signature of msg under pk, -1 otherwise. */
int  bs_ed25519_verify(const uint8_t sig[BS_ED25519_SIG], const void *msg,
                       size_t len, const uint8_t pk[BS_ED25519_PK]);

#endif
