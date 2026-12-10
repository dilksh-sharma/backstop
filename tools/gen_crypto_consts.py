#!/usr/bin/env python3
"""Derive every constant in src/core/ed25519.c from its definition.

    python3 tools/gen_crypto_consts.py           print the C tables
    python3 tools/gen_crypto_consts.py --check   compare against ed25519.c

Nothing is copied from another implementation:
  SHA-512 K[i]  first 64 bits of the fractional part of cbrt(prime i)  (FIPS 180-4)
  SHA-512 H[i]  first 64 bits of the fractional part of sqrt(prime i)
  Ed25519       p = 2^255-19, d = -121665/121666, B = (x, 4/5), I = sqrt(-1),
                L = 2^252 + 27742317777372353535851937790883648493  (RFC 8032)
All arithmetic is exact integer arithmetic.

SPDX-License-Identifier: Apache-2.0
"""
import os
import re
import sys


def primes(n):
    out, k = [], 2
    while len(out) < n:
        if all(k % q for q in out if q * q <= k):
            out.append(k)
        k += 1
    return out


def iroot(x, n):
    """floor(x ** (1/n)) for integers, exactly."""
    r = 1 << ((x.bit_length() + n - 1) // n)
    while True:
        s = ((n - 1) * r + x // r ** (n - 1)) // n
        if s >= r:
            break
        r = s
    while r ** n > x:
        r -= 1
    while (r + 1) ** n <= x:
        r += 1
    return r


M64 = (1 << 64) - 1
K512 = [iroot(q << 192, 3) & M64 for q in primes(80)]
H512 = [iroot(q << 128, 2) & M64 for q in primes(8)]

P = 2 ** 255 - 19
D = -121665 * pow(121666, P - 2, P) % P
D2 = 2 * D % P
Y = 4 * pow(5, P - 2, P) % P
I = pow(2, (P - 1) // 4, P)


def recover_x(y):
    xx = (y * y - 1) * pow(D * y * y + 1, P - 2, P) % P
    x = pow(xx, (P + 3) // 8, P)
    if (x * x - xx) % P:
        x = x * I % P
    assert (x * x - xx) % P == 0
    return x if x % 2 == 0 else P - x      # base point has even x


X = recover_x(Y)
L = 2 ** 252 + 27742317777372353535851937790883648493

assert (-X * X + Y * Y - 1 - D * X * X * Y * Y) % P == 0, "B not on curve"
assert I * I % P == P - 1


def limbs(v):
    return [(v >> (16 * i)) & 0xffff for i in range(16)]


def c_tables():
    out = ["static const uint64_t K512[80] = {"]
    for i in range(0, 80, 4):
        out.append("    " + ", ".join("0x%016xULL" % k for k in K512[i:i + 4]) + ",")
    out.append("};")
    out.append("static const uint64_t H512[8] = {")
    for i in range(0, 8, 4):
        out.append("    " + ", ".join("0x%016xULL" % h for h in H512[i:i + 4]) + ",")
    out.append("};")
    for name, v in (("D", D), ("D2", D2), ("X", X), ("Y", Y), ("I", I)):
        out.append("static const gf %s = { %s };" % (name, ", ".join("0x%04x" % w for w in limbs(v))))
    out.append("static const int64_t L[32] = { %s };" %
               ", ".join("0x%02x" % b for b in L.to_bytes(32, "little")))
    return "\n".join(out)


def check():
    src = open(os.path.join(os.path.dirname(__file__), "..", "src", "core", "ed25519.c")).read()

    def nums(name):
        m = re.search(r"\b%s\s*(?:\[\d*\])?\s*=\s*\{([^}]*)\}" % re.escape(name), src)
        assert m, "%s not found in ed25519.c" % name
        return [int(t.rstrip("ULul"), 0) for t in re.findall(r"0x[0-9a-fA-F]+[ULul]*|\b\d+\b", m.group(1))]

    want = {"K512": K512, "H512": H512, "D": limbs(D), "D2": limbs(D2), "X": limbs(X),
            "Y": limbs(Y), "I": limbs(I), "L": list(L.to_bytes(32, "little"))}
    bad = 0
    for name, w in want.items():
        got = nums(name)
        ok = got == w
        bad += not ok
        print("%-5s %s" % (name, "ok" if ok else "MISMATCH"))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--check" in sys.argv:
        sys.exit(check())
    print(c_tables())
