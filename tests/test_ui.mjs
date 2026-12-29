#!/usr/bin/env node
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import vm from "node:vm";
import { fileURLToPath } from "node:url";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const html = fs.readFileSync(path.join(ROOT, "web", "index.html"), "utf8");
const verHeader = fs.readFileSync(path.join(ROOT, "src", "version.h"), "utf8");

/* 1. Version matches src/version.h */
const mHdr = /#define\s+APP_VERSION\s+"([^"]+)"/.exec(verHeader);
const mMeta = /<meta\s+name="rd-ps5-version"\s+content="([^"]+)"/.exec(html);
assert.ok(mHdr && mMeta, "version markers present");
assert.equal(mMeta[1], mHdr[1], "web/index.html version matches src/version.h");

/* 2. Extract and syntax-check embedded JS */
const scripts = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)];
assert.ok(scripts.length >= 1, "embedded script block exists");
for (const [, code] of scripts) {
  new vm.Script(code, { filename: "web/index.html" });
}

/* 3. Verify key UI controls exist */
for (const id of [
  "quick-key-input", "dl-links", "dl-dest", "opt-extract", "opt-del-arc",
  "btn-start-dl", "queue-list", "ext-list", "storage-drives", "storage-rows",
  "set-apikey", "set-doh-preset", "log-view"
]) {
  assert.ok(html.includes(`id="${id}"`), `missing UI element #${id}`);
}

console.log("test_ui.mjs: OK (version " + mHdr[1] + ", JS syntax valid, all controls verified)");
