// The app's webOS service: starts the torrent engine (cj-engine, next to
// this file) when the app asks, and stops it when the app goes away.
//
// The app calls luna://com.corporaljackie.tv.engine/start with
// {subscribe: true, upload: bool} and keeps the call open. It gets
// {returnValue: true, port} once the engine listens. When the last open call
// ends (the app closed), the engine is stopped and its files removed.

"use strict";

const Service = require("webos-service");
const childProcess = require("child_process");
const fs = require("fs");
const path = require("path");
const pkg = require("./package.json");

const PORT = Number(process.env.CJ_PORT) || 11470; // Stremio's streaming-server port; only on 127.0.0.1
const STOP_AFTER_MS = Number(process.env.CJ_STOP_AFTER_MS) || 10000; // the app may reopen the call (a reload)

const service = new Service(pkg.name);
const engineBin = path.join(__dirname, "cj-engine");

let engine = null;
let ready = false;
let lastError = "";
let keepAlive = null;
let stopTimer = null;
const waiting = []; // calls that wait for the engine to listen
const open = new Set(); // subscriptions still open

// Node on the TV is old (8 on webOS 4): no recursive mkdir or rm there.
function mkdirp(dir) {
  if (fs.existsSync(dir)) return;
  mkdirp(path.dirname(dir));
  fs.mkdirSync(dir);
}

function rmTree(p) {
  let st;
  try {
    st = fs.lstatSync(p);
  } catch (e) {
    return;
  }
  if (st.isDirectory()) {
    for (const name of fs.readdirSync(p)) rmTree(path.join(p, name));
    fs.rmdirSync(p);
  } else fs.unlinkSync(p);
}

// Pieces go to the TV's storage, not /tmp (which lives in memory).
function cacheDir() {
  const candidates = [process.env.CJ_CACHE, "/media/developer/temp/cj-engine", path.join(__dirname, "cache"), "/tmp/cj-engine"];
  for (const dir of candidates) {
    if (!dir) continue;
    try {
      mkdirp(dir);
      fs.accessSync(dir, fs.constants.W_OK);
      return dir;
    } catch (e) {
      // Try the next one.
    }
  }
  return "/tmp/cj-engine";
}

function answerAll(reply) {
  while (waiting.length) waiting.shift().respond(reply);
}

function startEngine(upload) {
  const dir = cacheDir();
  // Leftovers of an earlier run (the TV was switched off mid-stream).
  try {
    rmTree(dir);
    mkdirp(dir);
  } catch (e) {
    // The engine makes it.
  }
  try {
    fs.chmodSync(engineBin, 0o755); // the package may drop the exec bit
  } catch (e) {
    // Read-only install: the bit is already there.
  }
  const args = ["--port", String(PORT), "--cache", dir];
  if (upload) args.push("--upload");
  ready = false;
  lastError = "";
  engine = childProcess.spawn(engineBin, args, { stdio: ["ignore", "pipe", "pipe"] });
  engine.stdout.on("data", (d) => {
    if (!ready && /listening/.test(String(d))) {
      ready = true;
      answerAll({ returnValue: true, port: PORT });
    }
  });
  engine.stderr.on("data", (d) => {
    lastError = String(d).slice(-300);
    console.error("cj-engine: " + lastError);
  });
  engine.on("error", (e) => {
    lastError = e.message;
  });
  engine.on("exit", (code) => {
    engine = null;
    ready = false;
    answerAll({ returnValue: false, errorText: "The torrent engine stopped (" + code + "). " + lastError });
    for (const msg of open) msg.respond({ returnValue: false, errorText: "The torrent engine stopped." });
  });
  if (!keepAlive) {
    // Keeps this service running while the engine does.
    service.activityManager.create("keepAlive", (activity) => {
      keepAlive = activity;
    });
  }
}

function stopEngine() {
  if (engine) engine.kill("SIGTERM");
  if (keepAlive) {
    service.activityManager.complete(keepAlive, () => undefined);
    keepAlive = null;
  }
}

service.register(
  "start",
  (msg) => {
    if (stopTimer) {
      clearTimeout(stopTimer);
      stopTimer = null;
    }
    if (msg.isSubscription) open.add(msg);
    if (!engine) startEngine(!!(msg.payload && msg.payload.upload));
    if (ready) msg.respond({ returnValue: true, port: PORT });
    else waiting.push(msg);
  },
  (msg) => {
    open.delete(msg);
    if (open.size === 0 && !stopTimer) {
      stopTimer = setTimeout(() => {
        stopTimer = null;
        if (open.size === 0) stopEngine();
      }, STOP_AFTER_MS);
    }
  }
);

service.register("stop", (msg) => {
  stopEngine();
  msg.respond({ returnValue: true });
});

service.register("status", (msg) => {
  msg.respond({ returnValue: true, running: !!engine, ready, port: PORT, lastError });
});
