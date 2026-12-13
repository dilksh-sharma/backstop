#!/usr/bin/env node
/*
 * record_gif.mjs - capture the dashboard replaying a QNX recording, as PNG
 * frames with their times, for the README GIF (scripts/make_gif.sh).
 *
 *   node tools/record_gif.mjs <chrome> [out_dir] [seconds] [width] [height]
 *
 * Serves www/ on a local port, opens index.html?replay=recordings/demo.json
 * in headless Chrome and screenshots it through the DevTools protocol as fast
 * as it can, writing out_dir/f00000.png ... and out_dir/frames.txt (an
 * ffmpeg concat list with the real time each frame was shown). The frames
 * are the page's normal rendering of what the QNX target reported.
 *
 * Needs Node 22+ (built-in fetch and WebSocket). No dependencies.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
import { createServer } from "node:http";
import { readFile, mkdir, writeFile } from "node:fs/promises";
import { spawn } from "node:child_process";
import { join, extname, resolve } from "node:path";
import { tmpdir } from "node:os";

const [chrome, outDir = "build/gif", secs = "75", W = "1280", H = "800"] = process.argv.slice(2);
if (!chrome) { console.error("usage: record_gif.mjs <chrome> [out_dir] [seconds] [width] [height]"); process.exit(2); }

const WWW = resolve("www");
const TYPES = { ".html": "text/html", ".js": "text/javascript", ".css": "text/css", ".json": "application/json", ".svg": "image/svg+xml", ".png": "image/png" };
const server = createServer(async (req, res) => {
  const p = join(WWW, decodeURIComponent(new URL(req.url, "http://x").pathname));
  if (!p.startsWith(WWW)) { res.writeHead(403).end(); return; }
  try {
    const body = await readFile(p.endsWith("/") || p === WWW ? join(p, "index.html") : p);
    res.writeHead(200, { "content-type": TYPES[extname(p)] || "application/octet-stream" }).end(body);
  } catch { res.writeHead(404).end(); }   // /api/* is 404: the page falls back to the recording
});
await new Promise(r => server.listen(0, "127.0.0.1", r));
const port = server.address().port;

const dbg = 9300 + Math.floor(Math.random() * 500);
const proc = spawn(chrome, ["--headless=new", `--remote-debugging-port=${dbg}`, `--window-size=${W},${H}`,
  "--hide-scrollbars", "--force-device-scale-factor=1", `--user-data-dir=${join(tmpdir(), "bs-gif-" + dbg)}`, "about:blank"],
  { stdio: "ignore" });

let targets;
for (let i = 0; i < 50 && !targets; i++) {
  await new Promise(r => setTimeout(r, 200));
  try { targets = await (await fetch(`http://127.0.0.1:${dbg}/json`)).json(); } catch {}
}
const page = targets.find(t => t.type === "page");
const ws = new WebSocket(page.webSocketDebuggerUrl);
await new Promise(r => ws.addEventListener("open", r));
let id = 0; const pending = new Map();
ws.addEventListener("message", ev => {
  const m = JSON.parse(ev.data);
  if (m.id && pending.has(m.id)) { pending.get(m.id)(m); pending.delete(m.id); }
});
const send = (method, params = {}) => new Promise(r => { const i = ++id; pending.set(i, r); ws.send(JSON.stringify({ id: i, method, params })); });

await send("Emulation.setDeviceMetricsOverride", { width: +W, height: +H, deviceScaleFactor: 1, mobile: false });
await send("Page.enable");
await send("Page.navigate", { url: `http://127.0.0.1:${port}/index.html?replay=recordings/demo.json` });
await new Promise(r => setTimeout(r, 1500));
// Restart the replay so frame 0 is the start of the recording.
await send("Runtime.evaluate", { expression: "REPLAY && replayStart()" });

await mkdir(outDir, { recursive: true });
const t0 = performance.now(), list = [];
let n = 0, last = null;
while (performance.now() - t0 < +secs * 1000) {
  const t = performance.now();
  const r = await send("Page.captureScreenshot", { format: "png" });
  const name = `f${String(n++).padStart(5, "0")}.png`;
  await writeFile(join(outDir, name), Buffer.from(r.result.data, "base64"));
  if (last) list.push(`file '${last.name}'\nduration ${((t - last.t) / 1000).toFixed(3)}`);
  last = { name, t };
}
list.push(`file '${last.name}'\nduration 0.1\nfile '${last.name}'`);
await writeFile(join(outDir, "frames.txt"), list.join("\n") + "\n");
console.log(`${n} frames in ${((performance.now() - t0) / 1000).toFixed(1)} s -> ${outDir}`);
ws.close(); proc.kill(); server.close();
