// Run / test lens targets (src/runnables.ts, D265) under plain node (type stripping, node >= 23.6).
import assert from "node:assert/strict";
import * as path from "node:path";
import { findMain, maxLensDocument, projectRoot, runTarget } from "../src/runnables.ts";

const root = path.resolve("/work/app");
const exists = (p) => p === path.join(root, "crux.toml");
const clynxRoot = path.resolve("/work/clynx-app");
const clynxExists = (p) => p === path.join(clynxRoot, "clynx.toml");

const main = "module app;\n\nfn main(): i32 {\n    return 0;\n}\n";
assert.equal(findMain(main), main.indexOf("fn main"));
assert.equal(findMain("// fn main(): i32 {}\nfn other(): i32 { return 0; }\n"), -1);
assert.equal(findMain("/*\nfn main(): i32 {}\n*/\n"), -1);
assert.equal(findMain("fn mainly(): i32 { return 0; }\n"), -1);
const indented = "  pub fn main(): i32 { return 0; }\n";
assert.equal(findMain(indented), indented.indexOf("fn"));
const annotated = "@target::os(\"linux\") pub fn main(): i32 { return 0; }\n";
assert.equal(findMain(annotated), annotated.indexOf("fn main"));
const modified = "export inline fn main(): i32 { return 0; }\n";
assert.equal(findMain(modified), modified.indexOf("fn main"));
assert.equal(findMain("let fn main(): i32 {}\n"), -1);
assert.equal(findMain("x".repeat(maxLensDocument + 1)), -1);
// D358: comments and text literals as the lexer scans them, not a `/*` search.
const lineComment = "// see /* note\nfn main(): i32 { return 0; }\n";
assert.equal(findMain(lineComment), lineComment.indexOf("fn main"));
const quoted = "const OPEN: str = \"/*\";\nfn main(): i32 { return 0; }\n";
assert.equal(findMain(quoted), quoted.indexOf("fn main"));
const escaped = "const Q: str = \"\\\" /*\";\nfn main(): i32 { return 0; }\n";
assert.equal(findMain(escaped), escaped.indexOf("fn main"));
const closedInText = "/* \"*/\nfn main(): i32 {}\n*/\nfn main(): i32 { return 0; }\n";
assert.equal(findMain(closedInText), closedInText.indexOf("fn main")); // comments ignore quotes
assert.equal(findMain("/* open\nfn main(): i32 {}\n"), -1);
assert.equal(findMain("fn other() {}\n/* a */ /*\nfn main(): i32 {}\n*/\n"), -1);

assert.deepEqual(runTarget(path.join(root, "src", "main.cx"), main, exists),
                 { offset: main.indexOf("fn main"), kind: "run", root });
assert.deepEqual(runTarget(path.join(root, "tests", "adds.cx"), main, exists),
                 { offset: main.indexOf("fn main"), kind: "test", root });
// tests/ below the root only; a nested tests/ dir is an ordinary program.
assert.equal(runTarget(path.join(root, "src", "tests", "x.cx"), main, exists).kind, "run");
assert.equal(runTarget(path.join(root, "src", "lib.cx"), "fn helper(): i32 { return 1; }\n", exists), undefined);
assert.equal(runTarget(path.resolve("/elsewhere/main.cx"), main, exists), undefined);
assert.equal(projectRoot(path.join(root, "a", "b", "c.cx"), exists), root);
assert.equal(projectRoot(path.join(clynxRoot, "a", "b", "c.cx"), clynxExists), clynxRoot);

console.log("check-runnables: ok");
