// Runs a generated doc site's search.js (src/doc/html.cpp search_script) under node with JS on, no npm
// deps: a tiny fake DOM with exactly the APIs search.js uses (currentScript.getAttribute, getElementById,
// createElement, appendChild / removeChild / firstChild, querySelector("a"), addEventListener, hidden,
// value, href, textContent, className, window.location.href). Driven by tests/test_doc_site.py.
//
// usage: node doc_search_harness.js SITE_DIR DATA_ROOT [--no-index] QUERY...
// stdout: one JSON object {hidden, queries: {QUERY: {rows: [[code, kind, href]...], enter: href|null}}}.
// A QUERY typed into the box fires "input"; then an Enter "keydown" records where the page would go.
"use strict";
const fs = require("fs");
const path = require("path");
const vm = require("vm");

class Element {
  constructor(tag, id) {
    this.tagName = tag.toUpperCase();
    this.id = id || "";
    this.children = [];
    this.handlers = {};
    this.attributes = {};
    this.hidden = false;
    this.value = "";
    this.href = "";
    this.textContent = "";
    this.className = "";
  }
  get firstChild() { return this.children[0] || null; }
  appendChild(child) { this.children.push(child); return child; }
  removeChild(child) {
    const at = this.children.indexOf(child);
    if (at < 0) { throw new Error("removeChild: not a child"); }
    this.children.splice(at, 1);
    return child;
  }
  getAttribute(name) { return name in this.attributes ? this.attributes[name] : null; }
  addEventListener(type, handler) { (this.handlers[type] = this.handlers[type] || []).push(handler); }
  dispatch(type, event) { for (const handler of this.handlers[type] || []) { handler(event || {}); } }
  querySelector(selector) {
    if (!/^[a-z]+$/.test(selector)) { throw new Error("querySelector: unsupported selector " + selector); }
    for (const child of this.children) {
      if (child.tagName === selector.toUpperCase()) { return child; }
      const inner = child.querySelector(selector);
      if (inner) { return inner; }
    }
    return null;
  }
  text() { return this.textContent + this.children.map((c) => c.text()).join(""); }
}

const args = process.argv.slice(2);
const site = args.shift();
const dataRoot = args.shift();
const noIndex = args[0] === "--no-index" ? args.shift() !== undefined : false;

const box = new Element("input", "crux-search");
box.hidden = true; // as html.cpp emits it: hidden until search.js runs
const list = new Element("ul", "crux-results");
const script = new Element("script");
script.attributes["data-root"] = dataRoot;
const location = { href: "" };
const document = {
  currentScript: null,
  getElementById: (id) => ({ "crux-search": box, "crux-results": list })[id] || null,
  createElement: (tag) => new Element(tag),
};
const window = { location };
const context = vm.createContext({ window, document });
window.window = window;
window.document = document;

function run(file) {
  vm.runInContext(fs.readFileSync(path.join(site, file), "utf8"), context, { filename: file });
}
if (!noIndex) { run("search-index.js"); }
document.currentScript = script;
run("search.js");
document.currentScript = null;

const out = { hidden: box.hidden, queries: {} };
for (const query of args) {
  box.value = query;
  box.dispatch("input");
  const rows = list.children.map((li) => {
    const a = li.children[0], kind = li.children[1];
    return [a.text(), kind.textContent, a.href];
  });
  location.href = "";
  box.dispatch("keydown", { key: "Enter" });
  out.queries[query] = { rows, enter: location.href || null };
}
process.stdout.write(JSON.stringify(out) + "\n");
