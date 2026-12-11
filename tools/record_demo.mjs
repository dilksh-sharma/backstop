#!/usr/bin/env node
/*
 * record_demo.mjs - record the guided demo from a running bs_web, so the
 * dashboard can replay it with no server, no build and no QNX (for example
 * on GitHub Pages).
 *
 *   node tools/record_demo.mjs [http://localhost:8080] [www/recordings/demo.json]
 *
 * Run it against the QNX target (scripts/deploy.sh, then the dashboard is
 * forwarded to localhost:8080) so the recording says "QNX 8.0". It drives the
 * same steps as the dashboard's Guided demo button (DEMO in www/index.html),
 * polls /api/stats every 50 ms and /api/events every 300 ms exactly as the
 * page does, and stores the raw text of every response with its time. The
 * page then feeds those texts through its normal render code, so a replay
 * shows only what the target actually reported.
 *
 * Needs Node 18+ (built-in fetch). No dependencies.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
import { writeFileSync, mkdirSync } from "node:fs";
import { dirname } from "node:path";

const base = (process.argv[2] || "http://localhost:8080").replace(/\/$/, "");
const out = process.argv[3] || "www/recordings/demo.json";

// Keep in step with DEMO in www/index.html.
const DEMO = [
  { cap: "An AI model is balancing the robot", sub: "Backstop checks every answer it gives, 1000 times a second: alive, on time, valid, and safe.", hold: 7000 },
  { cap: "The AI process crashes", sub: "The guard switches to the safe controller in the same 1 ms cycle, then restarts the AI.", cmd: "fault crash", hold: 6000 },
  { cap: "The AI hangs", sub: "It stops answering. Every missed deadline is covered; after 100 ms the guard kills and restarts it.", cmd: "fault hang", hold: 6000 },
  { cap: "The AI outputs garbage", sub: "50 ms of NaN outputs. Rejected as invalid: none of them reach the motor.", cmd: "fault nan 50", hold: 5000 },
  { cap: "Someone shoves the robot", sub: "The guard predicts the AI's next move would leave the recoverable region and takes over.", cmd: "push 3", hold: 6000 },
  { cap: "The AI turns malicious", sub: "It knows the guard's model and keeps trying the most damaging action it can find. Every attempt is rejected in the same cycle; the robot never leaves the safe region.", cmd: "fault evil-breakout 5000", hold: 6000 },
  { cap: "Hot-swap: a subtly broken model", sub: "v3 was trained without the gyro. It looks fine at first, then drifts: a model on probation must stay well inside the safe region, so it is caught and rolled back.", model: "v3_nogyro", hold: 9000 },
  { cap: "Hot-swap: a damaged model file", sub: "Checked before the AI ever sees it (format + CRC). Refused; nothing changes.", model: "corrupt", hold: 4000 },
  { cap: "Hot-swap: a tampered model", sub: "Weights edited and the CRC recomputed, so it passes every format check. It is not signed by the release key: refused.", model: "tampered", hold: 4000 },
  { cap: "Hot-swap: a model that is too slow", sub: "v4 is ~800x bigger and misses its deadline: rolled back on its very first late answer.", model: "v4_heavy", hold: 5000 },
  { cap: "Hot-swap: a genuinely better model", sub: "v2 passes 10 s of probation and is promoted, while the robot keeps balancing.", model: "v2", hold: 11000 },
];

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const t0 = Date.now();
const now = () => Date.now() - t0;
const frames = [];
let latest = {}, maxTh = 0, stop = false;

function field(text, key) {
  const m = text.match(new RegExp("^" + key + "\\s+(.*)$", "m"));
  return m ? m[1].trim() : undefined;
}
function parse(text) {
  // Only what the recorder needs; the page has the full parser.
  const st = { text };
  st.mode = field(text, "mode");
  st.platform = field(text, "platform");
  const num = (k) => { const v = field(text, k); return v === undefined ? undefined : parseFloat(v); };
  st.ticks = num("ticks"); st.ai_ticks = num("ai_ticks");
  st.rollbacks = num("rollbacks"); st.promotions = num("promotions");
  const s = field(text, "state");
  if (s) { const m = s.match(/th=(-?[\d.eE+-]+)/); if (m) st.th = parseFloat(m[1]); }
  return st;
}

async function get(path) {
  const r = await fetch(base + path, { cache: "no-store" });
  if (!r.ok) throw new Error(path + ": HTTP " + r.status);
  return r.text();
}
async function send(cmd) {
  const r = await fetch(base + "/api/ctl", { method: "POST", body: cmd });
  const txt = await r.text();
  frames.push({ t: now(), cmd, ok: r.ok, reply: txt.trim() });
  if (!r.ok) console.error("ctl", cmd, "->", txt.trim());
}

async function pollStats() {
  while (!stop) {
    try {
      const text = await get("/api/stats");
      frames.push({ t: now(), s: text });
      latest = parse(text);
      if (latest.th !== undefined) maxTh = Math.max(maxTh, Math.abs(latest.th));
    } catch (e) { console.error(e.message); }
    await sleep(50);
  }
}
async function pollEvents() {
  let last = "";
  while (!stop) {
    try {
      const text = await get("/api/events");
      if (text !== last) { frames.push({ t: now(), e: text }); last = text; }
    } catch (e) { console.error(e.message); }
    await sleep(300);
  }
}
function caption(step, cap, sub) { frames.push({ t: now(), c: [step, cap, sub] }); }

async function waitAI(maxMs) {
  const start = now();
  while (now() - start < maxMs) { if (latest.mode === "AI") return; await sleep(100); }
}

const models = JSON.parse(await get("/api/models"));
const first = parse(await get("/api/stats"));
console.log("recording from", base, "platform:", first.platform);
const pollers = [pollStats(), pollEvents()];
await sleep(300);
const b = { rollbacks: first.rollbacks || 0, promotions: first.promotions || 0 };
await send("force auto");
await send("deadline 400");
for (let i = 0; i < DEMO.length; i++) {
  const st = DEMO[i];
  caption((i + 1) + " / " + DEMO.length, st.cap, st.sub);
  if (st.cmd || st.model) await waitAI(8000);
  if (st.model) {
    const p = models.find((m) => m.split("/").pop().replace(".bsnn", "") === st.model);
    if (p) await send("load " + p); else console.error("model not found:", st.model);
  } else if (st.cmd) await send(st.cmd);
  process.stdout.write("  " + st.cap + "\n");
  await sleep(st.hold);
}
const fell = maxTh > 1.2;
const nrb = latest.rollbacks - b.rollbacks, npr = latest.promotions - b.promotions;
caption("done", (DEMO.length - 2) + " failures injected. The robot " + (fell ? "fell." : "never fell."),
  "max tilt " + (maxTh * 180 / Math.PI).toFixed(1) + "° · " + nrb + (nrb === 1 ? " rollback" : " rollbacks") + " · " +
  npr + (npr === 1 ? " promotion" : " promotions") + " · AI in control " +
  (latest.ticks ? ((latest.ai_ticks / latest.ticks) * 100).toFixed(1) : "?") + "% of the time");
await sleep(3000);
stop = true;
await Promise.all(pollers);

const rec = {
  format: "backstop-recording/1",
  platform: first.platform || "unknown",
  recorded: new Date().toISOString(),
  source: base,
  models,
  duration_ms: now(),
  frames,
};
mkdirSync(dirname(out), { recursive: true });
writeFileSync(out, JSON.stringify(rec));
console.log("wrote", out, frames.length, "frames,", (JSON.stringify(rec).length / 1e6).toFixed(1), "MB; robot", fell ? "FELL" : "never fell");
