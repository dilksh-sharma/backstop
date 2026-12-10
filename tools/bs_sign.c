/*
 * bs_sign - sign Backstop models for release (Ed25519).
 *
 *   bs_sign keygen <secret.key> <public.key>   new release key pair
 *   bs_sign sign   <secret.key> <model.bsnn>...  writes <model.bsnn>.sig
 *   bs_sign verify <public.key> <model.bsnn>     exit 0 if <model>.sig is valid
 *   bs_sign hex    <seed-hex> <msg-hex>          prints "pk sig" (for testing)
 *
 * The guard holds only the public key (backstopd -K). A model update is
 * accepted only with a valid signature over the exact model bytes, so a
 * model that was tampered with, or built by anyone without the secret key,
 * is refused before the AI ever loads it. Keep the secret key off the robot.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define _POSIX_C_SOURCE 200809L
#include "backstop/ed25519.h"
#include "backstop/signing.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int write_file(const char *path, const void *buf, size_t n)
{
    FILE *fp = fopen(path, "wb");
    if (!fp || fwrite(buf, 1, n, fp) != n) { perror(path); if (fp) fclose(fp); return -1; }
    return fclose(fp);
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t unhex(const char *s, uint8_t *out, size_t max)
{
    size_t n = 0;
    while (s[0] && s[1] && n < max) {
        int a = hexval(s[0]), b = hexval(s[1]);
        if (a < 0 || b < 0) break;
        out[n++] = (uint8_t)(a * 16 + b);
        s += 2;
    }
    return n;
}

static void puthex(const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) printf("%02x", b[i]);
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "";
    if (!strcmp(cmd, "keygen") && argc == 4) {
        uint8_t seed[32], pk[32], sk[64];
        FILE *fp = fopen("/dev/urandom", "rb");
        if (!fp || fread(seed, 1, sizeof seed, fp) != sizeof seed) {
            fprintf(stderr, "bs_sign: no /dev/urandom\n");
            return 1;
        }
        fclose(fp);
        bs_ed25519_keypair(pk, sk, seed);
        if (write_file(argv[2], sk, sizeof sk) || write_file(argv[3], pk, sizeof pk)) return 1;
        printf("public key ");
        puthex(pk, 32);
        printf("\n");
        return 0;
    }
    if (!strcmp(cmd, "sign") && argc >= 4) {
        uint8_t sk[64];
        size_t n;
        void *k = bs_read_file(argv[2], 64, &n);
        if (!k || n != 64) { fprintf(stderr, "bs_sign: %s is not a secret key\n", argv[2]); return 1; }
        memcpy(sk, k, 64);
        free(k);
        for (int i = 3; i < argc; i++) {
            void *m = bs_read_file(argv[i], 64u << 20, &n);
            if (!m) { perror(argv[i]); return 1; }
            uint8_t sig[64];
            bs_ed25519_sign(sig, m, n, sk);
            free(m);
            char out[1024];
            snprintf(out, sizeof out, "%s.sig", argv[i]);
            if (write_file(out, sig, sizeof sig)) return 1;
            printf("signed %s\n", argv[i]);
        }
        memset(sk, 0, sizeof sk);
        return 0;
    }
    if (!strcmp(cmd, "verify") && argc == 4) {
        uint8_t pk[32];
        if (bs_load_public_key(argv[2], pk) != 0) { fprintf(stderr, "bs_sign: bad public key\n"); return 1; }
        char why[64];
        int rc = bs_model_verify(argv[3], pk, why, sizeof why);
        printf("%s: %s\n", argv[3], rc == 0 ? "signature OK" : why);
        return rc == 0 ? 0 : 1;
    }
    if (!strcmp(cmd, "hex") && argc == 4) {
        uint8_t seed[32], pk[32], sk[64], sig[64];
        static uint8_t msg[1 << 16];
        if (unhex(argv[2], seed, 32) != 32) return 2;
        size_t n = unhex(argv[3], msg, sizeof msg);
        bs_ed25519_keypair(pk, sk, seed);
        bs_ed25519_sign(sig, msg, n, sk);
        int ok = bs_ed25519_verify(sig, msg, n, pk) == 0;
        puthex(pk, 32);
        printf(" ");
        puthex(sig, 64);
        printf(" %s\n", ok ? "verifies" : "FAILS");
        return ok ? 0 : 1;
    }
    fprintf(stderr,
            "usage: bs_sign keygen <secret.key> <public.key>\n"
            "       bs_sign sign   <secret.key> <model.bsnn>...\n"
            "       bs_sign verify <public.key> <model.bsnn>\n");
    return 2;
}
