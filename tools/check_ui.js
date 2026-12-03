#!/usr/bin/env node
// Smoke test for the web interface: runs the page's script against a stub of the browser
// and fails if it throws before reaching its end (a typo there leaves a blank page on the
// Link). Takes the page as built, so with tools/dev_server.py running:
//
//     curl -s http://localhost:8064/ | node tools/check_ui.js
//     curl -s --compressed http://sc64link.local/ | node tools/check_ui.js
const page = require("fs").readFileSync(0, "utf8");
const script = page.match(/<script>\n"use strict";([\s\S]*)<\/script>/);
if (!script) { console.log("no script found in the page"); process.exit(1); }
const any = () => new Proxy(function () {}, {
  get: (t, k) => k === Symbol.toPrimitive ? () => "" : k === "length" ? 0 : k === "forEach" || k === "map" ? () => [] : any(),
  apply: () => any(), construct: () => any(), set: () => true });
Object.assign(globalThis, { document: any(), history: any(), localStorage: { getItem: () => null, setItem() {} },
  location: { port: "", protocol: "http:", hash: "#home", reload() {} }, matchMedia: () => ({ matches: false }),
  fetch: () => new Promise(() => {}), setInterval: () => 0, addEventListener() {} });
Object.defineProperty(globalThis, "navigator", { value: { languages: ["en"] }, configurable: true });
globalThis.window = globalThis;
try { new Function(script[1])(); console.log("the page's script runs to its end"); }
catch (error) { console.log("the page's script stops: " + error.message); process.exit(1); }
