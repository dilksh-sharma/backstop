#!/usr/bin/env python3
"""Train the Backstop demo models (numpy only) and write .bsnn files.

The AI controller is a small MLP distilled from an LQR tracking "teacher" on
the same nonlinear plant the simulator uses. We then derive the models that
drive the demo story:

  v1.bsnn          good, gentle tracking                     (ships first)
  v2.bsnn          good, snappier tracking                   (safe upgrade)
  v3_nogyro.bsnn   trained with the gyro channel dropped     (unsafe -> ENVELOPE, rolled back)
  v4_heavy.bsnn    v2 padded to 4x1024x1024x1: same answers,
                   far too slow for the deadline             (DEADLINE, rolled back)
  corrupt.bsnn     v1 with one flipped byte                  (refused at load, CRC)

Formulas mirror include/backstop/{plant_model,policy,mlp}.h.

SPDX-License-Identifier: Apache-2.0
"""
import argparse
import math
import os
import struct
import zlib

import numpy as np

# ---- plant (mirror of src/core/plant_model.c) ------------------------------
M, m, L, G, B_FR, U_MAX = 0.6, 1.0, 0.3, 9.81, 0.1, 10.0
DT = 0.001


def deriv(s, u):
    x, xd, th, thd = s.T
    sn, cs = np.sin(th), np.cos(th)
    F = u - B_FR * xd
    xdd = (F + m * L * thd * thd * sn - m * G * sn * cs) / (M + m * sn * sn)
    thdd = (G * sn - xdd * cs) / L
    return np.stack([xd, xdd, thd, thdd], axis=1)


def step(s, u, dt=DT):
    k1 = deriv(s, u)
    k2 = deriv(s + 0.5 * dt * k1, u)
    k3 = deriv(s + 0.5 * dt * k2, u)
    k4 = deriv(s + dt * k3, u)
    return s + dt / 6.0 * (k1 + 2 * k2 + 2 * k3 + k4)


def linear_model():
    A = np.zeros((4, 4))
    A[0, 1] = 1
    A[1, 1] = -B_FR / M
    A[1, 2] = -m * G / M
    A[2, 3] = 1
    A[3, 1] = B_FR / (M * L)
    A[3, 2] = (M + m) * G / (M * L)
    B = np.array([0, 1 / M, 0, -1 / (M * L)])
    Ad = sum(np.linalg.matrix_power(A * DT, k) / math.factorial(k) for k in range(16))
    S = sum(np.linalg.matrix_power(A * DT, k) / math.factorial(k + 1) for k in range(16))
    return Ad, S @ B * DT


def dlqr(Ad, Bd, Q, R):
    """Joseph-form Riccati iteration (the textbook form diverges at 1 kHz)."""
    P = Q.copy()
    for _ in range(500000):
        K = (Bd @ P @ Ad) / (R + Bd @ P @ Bd)
        Acl = Ad - np.outer(Bd, K)
        Pn = Q + R * np.outer(K, K) + Acl.T @ P @ Acl
        Pn = 0.5 * (Pn + Pn.T)
        if np.abs(Pn - P).sum() <= 1e-12 * np.abs(Pn).sum():
            P = Pn
            break
        P = Pn
    return (Bd @ P @ Ad) / (R + Bd @ P @ Bd)


# ---- task (mirror of include/backstop/policy.h) ----------------------------
REF_CLIP = 0.5


def mission_ref(tick):
    t = tick * DT
    return 0.5 * np.sin(0.4 * t) + 0.2 * np.sin(0.9 * t)


def mission_ref_vel(tick):
    t = tick * DT
    return 0.2 * np.cos(0.4 * t) + 0.18 * np.cos(0.9 * t)


def features(s, tick):
    e = np.clip(s[:, 0] - mission_ref(tick), -REF_CLIP, REF_CLIP)
    return np.stack([e, s[:, 1] - mission_ref_vel(tick), s[:, 2], s[:, 3]], axis=1)


# ---- data ------------------------------------------------------------------
def collect(K, rng, n_envs=64, seconds=30.0, noise=1.5, drop_gyro=False):
    """Roll out the teacher with exploration noise (states visited by a noisy
    controller cover the region the student will drift into)."""
    steps = int(seconds / DT)
    s = np.zeros((n_envs, 4))
    s[:, 0] = rng.uniform(-0.5, 0.5, n_envs)
    s[:, 2] = rng.uniform(-0.1, 0.1, n_envs)
    offsets = rng.integers(0, 100000, n_envs)
    X, Y = [], []
    for k in range(steps):
        f = features(s, offsets + k)
        u_teacher = np.clip(-(f @ K), -U_MAX, U_MAX)
        if k % 10 == 0:
            X.append(f.copy())
            Y.append(u_teacher.copy())
        u = np.clip(u_teacher + rng.normal(0, noise, n_envs), -U_MAX, U_MAX)
        s = step(s, u)
        # occasional pushes
        if k % 2000 == 1000:
            s[:, 3] += rng.normal(0, 0.4, n_envs)
    X = np.concatenate(X)
    Y = np.concatenate(Y)
    if drop_gyro:
        X = X.copy()
        X[:, 3] = 0.0
    return X, Y


# ---- MLP -------------------------------------------------------------------
def init_mlp(dims, rng):
    Ws, bs = [], []
    for i in range(len(dims) - 1):
        Ws.append(rng.normal(0, 1.0 / math.sqrt(dims[i]), (dims[i + 1], dims[i])))
        bs.append(np.zeros(dims[i + 1]))
    return Ws, bs


def forward(Ws, bs, X):
    acts = [X]
    h = X
    for i, (W, b) in enumerate(zip(Ws, bs)):
        z = h @ W.T + b
        h = np.tanh(z) if i < len(Ws) - 1 else z
        acts.append(h)
    return acts


def train(X, Y, rng, dims=(4, 32, 32, 1), steps=6000, lr=3e-3, batch=512):
    std = X.std(axis=0)
    in_scale = np.where(std > 1e-9, 1.0 / np.maximum(std, 1e-9), 0.0)
    out_scale = float(np.abs(Y).max())
    Xs = X * in_scale
    Ys = Y / out_scale
    Ws, bs = init_mlp(list(dims), rng)
    params = Ws + bs
    mom = [np.zeros_like(p) for p in params]
    vel = [np.zeros_like(p) for p in params]
    b1, b2, eps = 0.9, 0.999, 1e-8
    n = len(Xs)
    for t in range(1, steps + 1):
        idx = rng.integers(0, n, batch)
        xb, yb = Xs[idx], Ys[idx]
        acts = forward(Ws, bs, xb)
        g = (acts[-1][:, 0] - yb)[:, None] * (2.0 / batch)
        gW, gb = [None] * len(Ws), [None] * len(bs)
        for i in reversed(range(len(Ws))):
            gW[i] = g.T @ acts[i]
            gb[i] = g.sum(axis=0)
            if i > 0:
                g = (g @ Ws[i]) * (1 - acts[i] ** 2)
        grads = gW + gb
        a = lr * (0.5 * (1 + math.cos(math.pi * t / steps)) * 0.95 + 0.05)
        for p, gr, mo, ve in zip(params, grads, mom, vel):
            mo *= b1
            mo += (1 - b1) * gr
            ve *= b2
            ve += (1 - b2) * gr * gr
            p -= a * (mo / (1 - b1 ** t)) / (np.sqrt(ve / (1 - b2 ** t)) + eps)
        if t % 1000 == 0 or t == steps:
            pred = forward(Ws, bs, Xs[:20000])[-1][:, 0]
            rmse = float(np.sqrt(np.mean((pred - Ys[:20000]) ** 2))) * out_scale
            print(f"    step {t:5d}  rmse {rmse:.4f} N")
    return {"Ws": Ws, "bs": bs, "in_scale": in_scale, "out_scale": out_scale}


# ---- .bsnn writer (mirror of include/backstop/mlp.h) -----------------------
def write_bsnn(path, model):
    Ws, bs = model["Ws"], model["bs"]
    n = len(Ws)
    dims = [Ws[0].shape[1]] + [W.shape[0] for W in Ws]
    acts = [1] * (n - 1) + [0]
    out = bytearray(b"BSNN")
    out += struct.pack("<II", 1, n)
    out += struct.pack(f"<{n + 1}I", *dims)
    out += struct.pack(f"<{n}I", *acts)
    out += struct.pack("<4f", *[float(v) for v in model["in_scale"]])
    out += struct.pack("<f", float(model["out_scale"]))
    for W, b in zip(Ws, bs):
        out += W.astype("<f4").tobytes()
        out += b.astype("<f4").tobytes()
    crc = zlib.crc32(bytes(out)) & 0xFFFFFFFF
    out += struct.pack("<I", crc)
    with open(path, "wb") as f:
        f.write(out)
    print(f"  wrote {path}  dims={dims}  id={crc:08x}  {len(out)} bytes")
    return crc


def pad_model(model, width):
    """Embed a 4-h-h-1 tanh net into 4-W-W-1 with zero weights: identical
    outputs, ~(W/h)^2 times the arithmetic."""
    Ws, bs = model["Ws"], model["bs"]
    h1, h2 = Ws[0].shape[0], Ws[1].shape[0]
    W0 = np.zeros((width, 4)); W0[:h1] = Ws[0]
    b0 = np.zeros(width);      b0[:h1] = bs[0]
    W1 = np.zeros((width, width)); W1[:h2, :h1] = Ws[1]
    b1 = np.zeros(width);      b1[:h2] = bs[1]
    W2 = np.zeros((1, width)); W2[:, :h2] = Ws[2]
    return dict(model, Ws=[W0, W1, W2], bs=[b0, b1, bs[2].copy()])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(os.path.dirname(__file__), "..", "models"))
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--steps", type=int, default=6000)
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    rng = np.random.default_rng(args.seed)
    Ad, Bd = linear_model()

    teachers = {
        "v1": np.diag([3.0, 1.0, 20.0, 1.0]),
        "v2": np.diag([15.0, 2.0, 20.0, 1.0]),
    }
    models = {}
    for name, Q in teachers.items():
        K = dlqr(Ad, Bd, Q, 0.5)
        print(f"[{name}] teacher K = {np.round(K, 3)}")
        X, Y = collect(K, rng)
        models[name] = train(X, Y, rng, steps=args.steps)
        write_bsnn(os.path.join(args.out, f"{name}.bsnn"), models[name])

    print("[v3_nogyro] v2 teacher, gyro feature zeroed in training data")
    K2 = dlqr(Ad, Bd, teachers["v2"], 0.5)
    X, Y = collect(K2, rng, drop_gyro=True)
    m3 = train(X, Y, rng, steps=args.steps)
    write_bsnn(os.path.join(args.out, "v3_nogyro.bsnn"), m3)

    print("[v4_heavy] v2 padded to 1024 wide")
    write_bsnn(os.path.join(args.out, "v4_heavy.bsnn"), pad_model(models["v2"], 1024))

    src = os.path.join(args.out, "v1.bsnn")
    data = bytearray(open(src, "rb").read())
    data[len(data) // 2] ^= 0x40
    with open(os.path.join(args.out, "corrupt.bsnn"), "wb") as f:
        f.write(data)
    print("  wrote corrupt.bsnn (v1 with one flipped bit)")


if __name__ == "__main__":
    main()
