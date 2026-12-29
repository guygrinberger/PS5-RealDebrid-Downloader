#!/usr/bin/env node
/**
 * Captures deterministic desktop & mobile screenshots of the Web Dashboard (demo mode)
 * using headless Chromium over CDP (Node 22+ built-in WebSocket, zero npm dependencies).
 */
import { spawn, spawnSync } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const OUT = path.join(ROOT, "docs", "img");
fs.mkdirSync(OUT, { recursive: true });

function findBrowser() {
  if (process.env.CHROME) return process.env.CHROME;
  for (const c of ["chromium", "chromium-browser", "google-chrome", "google-chrome-stable"]) {
    const r = spawnSync("sh", ["-c", "command -v " + c], { encoding: "utf8" });
    if (r.status === 0 && r.stdout.trim()) return r.stdout.trim();
  }
  throw new Error("No Chromium/Chrome found");
}

function serveWeb() {
  const srv = http.createServer((req, res) => {
    const p = new URL(req.url, "http://x").pathname;
    if (p === "/" || p === "/index.html") {
      res.writeHead(200, { "Content-Type": "text/html; charset=utf-8" });
      res.end(fs.readFileSync(path.join(ROOT, "web", "index.html")));
    } else {
      res.writeHead(404);
      res.end();
    }
  });
  return new Promise((ok, fail) => {
    srv.on("error", fail);
    srv.listen(0, "127.0.0.1", () => ok(srv));
  });
}

async function launch(exe) {
  const profile = fs.mkdtempSync(path.join(os.tmpdir(), "ps5rd-shots-"));
  const proc = spawn(exe, [
    "--no-sandbox", "--headless=new", "--remote-debugging-port=0",
    "--user-data-dir=" + profile, "--no-first-run", "--no-default-browser-check",
    "--disable-gpu", "--disable-dev-shm-usage", "--disable-crash-reporter",
    "--hide-scrollbars", "--force-device-scale-factor=2",
    "--lang=en-US", "--disable-extensions", "about:blank"
  ], {
    stdio: ["ignore", "ignore", "pipe"],
    env: { ...process.env, XDG_CONFIG_HOME: profile, XDG_CACHE_HOME: profile }
  });
  let errLog = "";
  proc.stderr.on("data", (d) => { errLog += d.toString(); });

  const portFile = path.join(profile, "DevToolsActivePort");
  for (let i = 0; i < 80 && !fs.existsSync(portFile); i++) await new Promise((r) => setTimeout(r, 100));
  if (!fs.existsSync(portFile)) { proc.kill(); throw new Error("Chromium did not start: " + errLog.slice(0, 400)); }
  const port = fs.readFileSync(portFile, "utf8").split("\n")[0].trim();
  const targets = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
  const page = targets.find((t) => t.type === "page");
  const ws = new WebSocket(page.webSocketDebuggerUrl);
  await new Promise((ok, fail) => { ws.onopen = ok; ws.onerror = fail; });

  let seq = 0;
  const pending = new Map();
  ws.onmessage = (ev) => {
    const msg = JSON.parse(ev.data);
    if (msg.id && pending.has(msg.id)) {
      const p = pending.get(msg.id);
      pending.delete(msg.id);
      msg.error ? p.fail(new Error(msg.error.message)) : p.ok(msg.result);
    }
  };
  const send = (method, params = {}) => new Promise((ok, fail) => {
    const id = ++seq;
    pending.set(id, { ok, fail });
    ws.send(JSON.stringify({ id, method, params }));
  });
  const close = () => {
    ws.close();
    proc.kill();
    setTimeout(() => fs.rmSync(profile, { recursive: true, force: true }), 400);
  };
  return { send, close };
}

const srv = await serveWeb();
const base = `http://127.0.0.1:${srv.address().port}/?demo=1`;
const cdp = await launch(findBrowser());

try {
  const { send } = cdp;
  const js = async (expr) => {
    const r = await send("Runtime.evaluate", { expression: expr, awaitPromise: true, returnByValue: true });
    if (r.exceptionDetails) throw new Error(r.exceptionDetails.text);
    return r.result.value;
  };
  const settle = () => js(`new Promise(r => requestAnimationFrame(() => requestAnimationFrame(() => setTimeout(r, 120))))`);
  const shot = async (name, w, h, fullHeight = false) => {
    await send("Emulation.setDeviceMetricsOverride", { width: w, height: h, deviceScaleFactor: 2, mobile: w < 600 });
    await settle();
    const docH = fullHeight ? Math.min(1650, await js(`Math.ceil(document.documentElement.scrollHeight)`)) : h;
    const r = await send("Page.captureScreenshot", {
      format: "png",
      clip: { x: 0, y: 0, width: w, height: docH, scale: 1 },
      captureBeyondViewport: true
    });
    fs.writeFileSync(path.join(OUT, name), Buffer.from(r.data, "base64"));
    console.log("  saved docs/img/" + name + ` (${w}x${docH})`);
  };

  await send("Page.enable");
  await send("Runtime.enable");
  await send("Emulation.setDeviceMetricsOverride", { width: 1280, height: 920, deviceScaleFactor: 2, mobile: false });
  await send("Page.navigate", { url: base });
  await new Promise((r) => setTimeout(r, 500));
  /* Hide demo banner for clean product screenshots */
  await js(`document.getElementById("demo-banner").style.display = "none";`);

  /* 1. Main Dashboard */
  await js(`window.__rdApp.switchTab("download")`);
  await shot("dashboard.png", 1280, 960, true);

  /* 2. Real-Debrid Cloud */
  await js(`window.__rdApp.switchTab("cloud")`);
  await shot("cloud.png", 1280, 760, false);

  /* 3. Sony Disks & Archives */
  await js(`window.__rdApp.switchTab("storage")`);
  await shot("storage.png", 1280, 820, false);

  /* 4. Settings & nanoDNS DoH */
  await js(`window.__rdApp.switchTab("settings")`);
  await shot("settings.png", 1280, 960, true);

  /* 5. Mobile Dashboard */
  await js(`window.__rdApp.switchTab("download")`);
  await shot("mobile.png", 412, 920, false);
} finally {
  cdp.close();
  srv.close();
}
console.log("screenshots complete");
