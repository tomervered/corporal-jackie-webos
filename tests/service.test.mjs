// The webOS service, run on a computer: a stand-in for LG's webos-service
// module records what the service registers; the real engine (host build)
// is started and stopped through it.
//   CJ_ENGINE=/path/to/host/cj-engine node --test tests/service.test.mjs

import { test } from "node:test";
import assert from "node:assert/strict";
import { cpSync, mkdtempSync, mkdirSync, writeFileSync, existsSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, dirname } from "node:path";
import { fileURLToPath } from "node:url";
import { createRequire } from "node:module";
import http from "node:http";

const here = dirname(fileURLToPath(import.meta.url));
const engine = process.env.CJ_ENGINE;

function get(port, path) {
  return new Promise((resolve, reject) => {
    http.get({ host: "127.0.0.1", port, path }, (res) => {
      let body = "";
      res.on("data", (d) => (body += d));
      res.on("end", () => resolve({ status: res.statusCode, body }));
    }).on("error", reject);
  });
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

test("starts the engine for the app and stops it when the app goes", { skip: !engine && "set CJ_ENGINE" }, async () => {
  const dir = mkdtempSync(join(tmpdir(), "cj-service-"));
  cpSync(join(here, "..", "service"), dir, { recursive: true });
  cpSync(engine, join(dir, "cj-engine"));
  // Stand-in for webos-service.
  const mods = join(dir, "node_modules", "webos-service");
  mkdirSync(mods, { recursive: true });
  writeFileSync(
    join(mods, "index.js"),
    `module.exports = function Service(name) {
       global.__service = this;
       this.name = name;
       this.methods = {};
       this.activities = 0;
       this.register = (m, cb, cancel) => { this.methods[m] = { cb, cancel }; };
       this.activityManager = {
         create: (n, cb) => { this.activities++; cb({ id: n }); },
         complete: (a, cb) => { this.activities--; cb && cb(); },
       };
     };`
  );
  const port = 21000 + Math.floor(Math.random() * 2000);
  process.env.CJ_PORT = String(port);
  process.env.CJ_STOP_AFTER_MS = "300";
  process.env.CJ_CACHE = join(dir, "cache");
  createRequire(join(dir, "x.js"))("./index.js");
  const svc = global.__service;
  assert.equal(svc.name, "com.corporaljackie.tv.engine");
  assert.deepEqual(Object.keys(svc.methods).sort(), ["start", "status", "stop"]);

  const replies = [];
  const call = { isSubscription: true, payload: { subscribe: true, upload: false }, respond: (r) => replies.push(r) };
  svc.methods.start.cb(call);
  for (let i = 0; i < 50 && !replies.length; i++) await sleep(100);
  assert.deepEqual(replies[0], { returnValue: true, port });
  assert.equal(svc.activities, 1);
  assert.equal((await get(port, "/health")).body, "ok");
  assert.equal((await get(port, "/settings")).body, '{"upload":false}');
  assert.ok(existsSync(join(dir, "cache")));

  // A second call (the app reloaded) gets the running engine at once.
  const again = [];
  const second = { isSubscription: true, payload: {}, respond: (r) => again.push(r) };
  svc.methods.start.cb(second);
  assert.deepEqual(again[0], { returnValue: true, port });

  // Both calls end: the engine stops after the grace time.
  svc.methods.start.cancel(call);
  await sleep(500);
  assert.equal((await get(port, "/health")).body, "ok", "one call is still open");
  svc.methods.start.cancel(second);
  const status = [];
  for (let i = 0; i < 30; i++) {
    await sleep(100);
    const ok = await get(port, "/health").then(() => true, () => false);
    if (!ok) break;
  }
  svc.methods.status.cb({ respond: (r) => status.push(r) });
  assert.equal(status[0].running, false);
  assert.equal(svc.activities, 0);
  await assert.rejects(get(port, "/health"));
});
