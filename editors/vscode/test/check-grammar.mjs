// Tokenize the Crux syntax corpus with the TextMate grammar and fail on structural problems:
//   * a token scoped `invalid.*` (bad escape etc.),
//   * a string not closed on its own line (Crux strings are single-line),
//   * a block comment still open at the end of a file,
//   * a non-blank code character no rule scoped (only `source.crux`).
// Corpus: examples/**/*.cx, tests/formatter/*.cx and test/scopes/*.cx.
// Scope assertions live in test/scopes/*.cx (run by vscode-tmgrammar-test, see npm test).
// Usage: node test/check-grammar.mjs [--paths LIST] [extra.cx ...]
//   extras and every file named in LIST (one per line) are gated too;
//   scripts/check-editor-grammars.py --vscode passes the extracted compiler-test fixtures.

import fs from "node:fs";
import path from "node:path";
import { createRequire } from "node:module";
import { fileURLToPath } from "node:url";

const require = createRequire(import.meta.url);
const vsctm = require("vscode-textmate");
const oniguruma = require("vscode-oniguruma");

const here = path.dirname(fileURLToPath(import.meta.url));
const extensionRoot = path.resolve(here, "..");
const repoRoot = path.resolve(extensionRoot, "..", "..");
const grammarPath = path.join(extensionRoot, "syntaxes", "crux.tmLanguage.json");

const wasm = fs.readFileSync(require.resolve("vscode-oniguruma/release/onig.wasm"));
await oniguruma.loadWASM(wasm.buffer.slice(wasm.byteOffset, wasm.byteOffset + wasm.byteLength));
const registry = new vsctm.Registry({
    onigLib: Promise.resolve({
        createOnigScanner: (patterns) => new oniguruma.OnigScanner(patterns),
        createOnigString: (text) => new oniguruma.OnigString(text),
    }),
    loadGrammar: async (scopeName) =>
        scopeName === "source.crux"
            ? vsctm.parseRawGrammar(fs.readFileSync(grammarPath, "utf8"), grammarPath)
            : null,
});
const grammar = await registry.loadGrammar("source.crux");

function walk(dir, out = []) {
    if (!fs.existsSync(dir)) return out;
    for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
        const full = path.join(dir, entry.name);
        if (entry.isDirectory()) walk(full, out);
        else if (entry.name.endsWith(".cx")) out.push(full);
    }
    return out;
}

const files = [
    ...walk(path.join(repoRoot, "examples")).sort(),
    ...walk(path.join(repoRoot, "tests", "formatter")).sort(),
    // invalid*.cx are deliberate negative cases for the scope assertions.
    ...walk(path.join(extensionRoot, "test", "scopes"))
        .filter((f) => !path.basename(f).startsWith("invalid"))
        .sort(),
    ...extraFiles(process.argv.slice(2)),
];

function extraFiles(args) {
    const out = [];
    for (let i = 0; i < args.length; i++) {
        if (args[i] === "--paths") {
            const listing = fs.readFileSync(args[++i], "utf8");
            out.push(...listing.split(/\r?\n/).filter(Boolean).map((p) => path.resolve(p)));
        } else {
            out.push(path.resolve(args[i]));
        }
    }
    return out;
}
if (files.length === 0) {
    console.error("setup: no corpus files found");
    process.exit(2);
}

const scopeCounts = new Map();
const problems = [];
let lineCount = 0;

for (const file of files) {
    const relative = path.relative(repoRoot, file);
    const label = (relative.startsWith("..") ? file : relative).split(path.sep).join("/");
    const lines = fs.readFileSync(file, "utf8").split(/\r?\n/);
    let stack = vsctm.INITIAL;
    let fileProblems = 0;
    // c-debt-batch6: a hole continued past a `//` comment carries its literal to the next line.
    let carried = 0;
    const report = (line, message) => {
        if (fileProblems++ < 5) problems.push(`${label}:${line + 1}: ${message}`);
    };
    for (let i = 0; i < lines.length; i++) {
        const text = lines[i];
        lineCount++;
        const result = grammar.tokenizeLine(text, stack);
        let stringBalance = carried;
        carried = 0;
        for (const token of result.tokens) {
            const last = token.scopes.at(-1);
            // Raw `"""` text may span lines (D561); only single-line strings must balance.
            const raw = token.scopes.includes("string.quoted.triple.crux") ||
                token.scopes.includes("string.interpolated.triple.crux");
            if (!raw && last === "punctuation.definition.string.begin.crux") stringBalance++;
            if (!raw && last === "punctuation.definition.string.end.crux") stringBalance--;
            const piece = text.slice(token.startIndex, token.endIndex);
            for (const scope of token.scopes.slice(1)) {
                scopeCounts.set(scope, (scopeCounts.get(scope) ?? 0) + 1);
            }
            if (token.scopes.some((s) => s.startsWith("invalid."))) {
                report(i, `invalid token '${piece}' (${token.scopes.at(-1)})`);
            }
            if (token.scopes.length === 1 && piece.trim() !== "") {
                report(i, `unscoped code '${piece.trim()}'`);
            }
        }
        stack = result.ruleStack;
        if (stringBalance !== 0 && openScopes(grammar, stack).includes("meta.interpolation.crux")) {
            carried = stringBalance;
            continue;
        }
        // The grammar ends an unterminated string at the line end; catch that here.
        if (stringBalance !== 0) {
            report(i, "string literal not closed on its line");
        }
    }
    if (openScopes(grammar, stack).includes("comment.block.crux")) {
        report(lines.length - 1, "block comment still open at end of file");
    }
}

/** Scopes active at the start of the next line (tokenize an empty line on the stack). */
function openScopes(g, stack) {
    const probe = g.tokenizeLine("", stack);
    return probe.tokens.length ? probe.tokens[0].scopes : [];
}

const tracked = [
    "keyword.other.module.crux",
    "keyword.control.import.crux",
    "storage.type.function.crux",
    "entity.name.function.crux",
    "entity.name.type.crux",
    "storage.type.primitive.crux",
    "storage.type.binding.crux",
    "keyword.control.conditional.crux",
    "keyword.control.flow.return.crux",
    "keyword.control.exception.crux",
    "variable.other.enummember.crux",
    "support.function.builtin.crux",
    "constant.numeric.decimal.crux",
    "string.quoted.double.crux",
    "comment.line.double-slash.crux",
    "entity.name.function.decorator.crux",
];
console.log(`textmate crux: ${files.length} files, ${lineCount} lines, ${problems.length} problems`);
const missing = [];
for (const scope of tracked) {
    const count = scopeCounts.get(scope) ?? 0;
    if (count === 0) missing.push(scope);
}
console.log(
    "key scopes: " + tracked.map((s) => `${s.replace(/\.crux$/, "")}=${scopeCounts.get(s) ?? 0}`).join(" "),
);
for (const problem of problems) console.log(`FAIL ${problem}`);
for (const scope of missing) console.log(`FAIL key scope never produced: ${scope}`);
process.exit(problems.length || missing.length ? 1 : 0);
