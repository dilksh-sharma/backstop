# Security policy: the AI can only answer the guard

Backstop's guard checks every command the AI *sends it*. That only helps if
the AI can't go around the guard. A compromised AI process could otherwise:

- connect to the robot and drive the motor itself,
- write to `/dev/backstop/ctl`: force modes, load models, inject faults,
- read the guard's state,
- register a fake robot service or create paths under `/dev/backstop`.

On QNX 8.0 a **security policy** closes all of these in the kernel. Every
process runs with a *type*, and the policy says what each type may do.
Anything not allowed is denied.

## Result on QNX 8.0

`tools/bs_attack.c` plays a compromised AI and tries each attack. Measured
on the secure image (`scripts/qemu-image.sh --secure`):

| Attempt | No policy (root) | As the AI (`on -T doer_t bs_attack`) | As the operator (root shell, `user_root_t`) |
|---|---|---|---|
| Connect to the robot (`plantd`) | allowed¹ | **blocked** (EPERM) | **blocked** (EPERM) |
| Open the guard's control file | allowed | **blocked** (EACCES) | allowed |
| Open the guard's stats | allowed | **blocked** (EACCES) | allowed |
| Register a service name | allowed | **blocked** (EACCES) | blocked |
| Create `/dev/backstop/fake` | allowed | **blocked** (EPERM) | blocked |
| **Attempts allowed** | **5 of 6** | **0 of 5** | **2 of 5** |

¹ Without a policy, only `plantd`'s own "first client owns me" check stopped
the motor command itself. With the policy, the connection is refused by the
kernel.

While the attack runs, the real AI keeps balancing the robot in AI mode. The
full fault campaign (crash, hang, NaN, slow, push, all model updates) runs
unchanged on the secure image. **Not even the root shell can command the
robot directly. Only the guard can.**

## The policy

Two files in [`policy/`](../policy):

- **`backstop.secpol`**: hand-written. These are the rules that carry the
  safety argument; read this one.
- **`system.secpol`**: base rules every stock QNX 8.0 service on the QEMU
  image needs (filesystem, network, ssh, logging). Recorded with
  `secpolgenerate`, then reviewed. Backstop's own types were removed from it,
  so nothing the attack test did leaked into the policy.

`make policy` puts all type declarations first, then the rules, and compiles
the result with `secpolcompile` into `build/policy/full.bin`.

### Types

| Type | Process | May |
|---|---|---|
| `backstopd_t` | the guard | provide `/dev/backstop/*`; connect to the robot; start the AI as `doer_t` |
| `doer_t` | the AI | connect to the guard and open `/dev/backstop/doer`, nothing else |
| `plantd_t` | the robot | register `backstop_plant` |
| `bs_web_t` | the dashboard | connect to the guard and the network; observe and operate |
| `slm_t` | QNX's System Launch and Monitor | provide `/dev/slm`; start processes as `plantd_t`, `backstopd_t` or `bs_web_t` (not `doer_t`); observe the guard, to see that it is up |

`slm` starts the three services with their types and restarts any that dies
([`scripts/backstop-start.sh`](../scripts/backstop-start.sh)). Its rules were
recorded with `secpolgenerate` on the `--open` image while each service was
killed and restarted, then enforced: the attack result above was re-measured
with slm in place.

The guard starts the AI with
`secpol_posix_spawnattr_settypeid(NULL, &attr, "doer", 0)`. The policy maps
that through `derive_type backstopd_t doer doer_t;`, so the AI's type is
set by the guard, not by the AI or a launch script. Without a policy the
call does nothing, so the same binary runs on systems without one.

### Two layers

1. **Kernel: who may connect to whom.** Connecting to the robot is the
   guard's alone (`allow backstopd_t self:ability { channel_connect:plantd_t }`). No rule lets `doer_t` connect to
   `plantd_t`, so `name_open("backstop_plant")` fails before any message is
   sent. `allow_attach` is likewise given only to the guard (its four paths)
   and the robot (its one name).
2. **Guard: who may open which path.** The AI must be able to connect to
   the guard to answer it, and the management paths are served by the same
   process. So `backstopd` asks the policy in `io_open()` using a custom
   class:

   ```
   class backstop { doer observe operate };
   allow doer_t   backstopd_t:backstop doer;
   allow bs_web_t backstopd_t:backstop { observe operate };
   allow { user_root_t console_t } backstopd_t:backstop { observe operate };
   ```

   ```c
   perm_doer = secpol_get_permission(NULL, "backstop", "doer", 0);   /* at startup */
   ...
   if (secpol_check_permission(&ctp->info, self_type, perm) != 0) return EACCES;
   ```

   Without a policy, libsecpol falls back to requiring a root client, which
   is the right default for an operator interface.

The policy compiler also enforces that no type can gain privileges by
switching type unless that's declared (`gain_priv`). It flagged two such
paths, and both are now explicit in `backstop.secpol`: an ssh login becoming
`user_root_t`, and root starting a process as `doer_t` to run the attack test.

## How it was built

QNX's documented workflow:

1. `scripts/qemu-image.sh --open` boots with the policy loaded but nothing
   denied. `secpolgenerate` records every privilege each typed process uses.
2. The full fault campaign, model loads, dashboard and operator commands
   were all exercised. `/dev/secpolgenerate/policy` then listed **no missing
   rules**.
3. `scripts/qemu-image.sh --secure` boots the same policy enforced
   (`/proc/boot/secpol.bin`, pushed at boot by `secpolpush`).

## Signed model updates

The policy decides *who* may load a model (only the operator's type may
write `/dev/backstop/ctl`). It says nothing about *what* is loaded. A model
file is a few kilobytes of weights: anyone who can change the file on disk,
in transit or on the update server can change what the AI does. The CRC in
the file catches damage, not an attacker, who just recomputes it.

So model releases are signed. `bs_sign keygen` makes an Ed25519 key pair;
`bs_sign sign release.key model.bsnn` writes `model.bsnn.sig` (a signature
over the exact file bytes). The target only gets the 32-byte public key, and
`backstopd -K keys/release.pub`:

- refuses to start unless its initial model is signed, and
- refuses every `load` whose signature is missing or wrong, before the AI
  process ever sees the file. The robot keeps running on the current model.

On QNX 8.0:

```
# echo 'load /data/backstop/models/tampered.bsnn' > /dev/backstop/ctl
(the write fails: exit status 1)
# echo 'load /data/backstop/models/corrupt.bsnn' > /dev/backstop/ctl
# cat /dev/backstop/events
40 tick=238432 note ctl refused: model refused: bad signature
41 tick=239444 note ctl refused: model refused: crc mismatch
# backstopd -K keys/release.pub -m models/tampered.bsnn
backstopd: models/tampered.bsnn: bad signature
```

`models/tampered.bsnn` is v2 with one weight changed, the CRC recomputed,
and v2's genuine signature attached: it passes every format check and is
refused only by the signature. In the host campaign it is refused in 100 of
100 trials, while the genuine v2 is still promoted every time.

Ed25519 and SHA-512 are in [`src/core/ed25519.c`](../src/core/ed25519.c), no
library needed (QNX 8.0 ships OpenSSL, but this keeps the guard
dependency-free and the same on host and target). Every constant is derived
from its definition by [`tools/gen_crypto_consts.py`](../tools/gen_crypto_consts.py)
`--check`, and [`tools/check_ed25519.py`](../tools/check_ed25519.py) checks the
code against the RFC 8032 test vectors and 200 random keys and messages
against pyca/cryptography. Both run in CI. The secret key stays on the build
machine: `deploy.sh` copies only `keys/release.pub`.

## An idea that didn't work, and the fix

The first design gave the guard's two kinds of path different *channel
types* (`allow_attach backstopd_t /dev/backstop/doer backstop_doer_ch_t;`).
`secpolgenerate` reported those rules as unused: both channels carried the
guard's own type. Rather than depend on that, the guard checks a custom
permission itself (layer 2 above), which is the mechanism QNX documents for
resource managers that serve different clients differently.

## Limits

- The AI can connect to the guard's channels (it has to, to answer), so it
  could send *pulses* to them. Their effect is bounded: fake ticks within
  half a period are merged, and a deadline pulse arriving early in a cycle is
  ignored as stale. It can't reach the robot, and every command still goes
  through the four checks. A real deployment could additionally reject
  pulses that don't come from the kernel's timers.
- `system.secpol` was recorded for the stock `mkqnximage` QEMU image. A
  different board or service set needs its own base rules (same workflow).
- Signing proves a model came from whoever holds the release key, not that
  it is good: a signed but unsafe model (like `v3_nogyro`) still has to pass
  probation. Signature and probation catch different things. There is no
  key rotation or revocation yet: changing the key means redeploying
  `release.pub`.
- The guard itself is trusted. The policy limits what it can do (connect to
  the robot, start the AI), but a compromised guard is outside this model.
