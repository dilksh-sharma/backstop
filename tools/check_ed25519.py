#!/usr/bin/env python3
"""Check Backstop's Ed25519 (src/core/ed25519.c) against RFC 8032 test vectors
and against the independent implementation in Python's `cryptography` package.

    python3 tools/check_ed25519.py [build/host/bs_sign] [random cases]

Ed25519 signatures are deterministic, so for the same seed and message both
implementations must produce the same public key and the same signature.

SPDX-License-Identifier: Apache-2.0
"""
import os
import subprocess
import sys

BIN = sys.argv[1] if len(sys.argv) > 1 else "build/host/bs_sign"
N = int(sys.argv[2]) if len(sys.argv) > 2 else 200

# RFC 8032 section 7.1, tests 1-3: (seed, public key, message, signature)
RFC = [
    ("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
     "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
     "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"),
    ("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
     "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
     "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"),
    ("c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
     "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
     "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"),
]


def ours(seed, msg):
    out = subprocess.run([BIN, "hex", seed, msg], capture_output=True, text=True)
    pk, sig, verdict = out.stdout.split()
    return pk, sig, verdict


def main():
    fails = 0
    for i, (seed, pk, msg, sig) in enumerate(RFC, 1):
        p, s, v = ours(seed, msg)
        ok = p == pk and s == sig and v == "verifies"
        fails += not ok
        print(f"RFC 8032 test {i}: {'ok' if ok else 'MISMATCH'}")

    try:
        from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
        from cryptography.hazmat.primitives import serialization
    except ImportError:
        print("cryptography not installed: skipping the random cross-check")
        return 1 if fails else 0

    raw = serialization.Encoding.Raw
    for _ in range(N):
        seed = os.urandom(32)
        msg = os.urandom(int.from_bytes(os.urandom(2), "little") % 3000)
        key = Ed25519PrivateKey.from_private_bytes(seed)
        pk = key.public_key().public_bytes(raw, serialization.PublicFormat.Raw).hex()
        sig = key.sign(msg).hex()
        p, s, v = ours(seed.hex(), msg.hex())
        if (p, s, v) != (pk, sig, "verifies"):
            fails += 1
            print("MISMATCH seed", seed.hex(), "len", len(msg))
    print(f"random cross-check against cryptography: {N - fails if fails <= N else 0}/{N} identical"
          if not fails else f"{fails} failures")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
