// Run / test code lens targets (D265): pure text + file-system helpers, no `vscode` import, so
// test/check-runnables.mjs runs them under plain node. The lens itself lives in extension.ts.

import * as fs from "node:fs";
import * as path from "node:path";

/** Larger documents get no lens (the scan is linear, the cap keeps a huge file cheap). */
export const maxLensDocument = 8 * 1024 * 1024;
/** Directory levels searched upward for crux.toml. */
export const maxProjectDepth = 64;

export interface RunTarget {
    /** UTF-16 offset of the `fn` keyword of the free `fn main`. */
    offset: number;
    /** `crux test` for a program under the project's tests/ directory, else `crux run`. */
    kind: "run" | "test";
    /** The project directory (holds crux.toml); the task runs there. */
    root: string;
}

/**
 * Offset of the `fn` of the first free `fn main(` that starts a line (after optional same-line
 * annotations such as `@target::os("linux")` and modifiers such as `pub`), skipping comments and
 * text literals as the compiler's lexer does (D358). -1 when there is none.
 */
export function findMain(text: string): number {
    if (text.length > maxLensDocument) {
        return -1;
    }
    const pattern =
        /^([ \t]*(?:@[A-Za-z_][\w:]*(?:\([^)\n]*\))?[ \t]+)*(?:(?:pub|export|inline|noinline|unsafe|async)[ \t]+)*)fn[ \t]+main[ \t]*\(/gm;
    const skipped = nonCode(text);
    let next = 0;
    for (const match of text.matchAll(pattern)) {
        const fn = (match.index ?? 0) + match[1].length;
        while (next < skipped.length && skipped[next][1] <= fn) {
            ++next;
        }
        if (next === skipped.length || fn < skipped[next][0]) {
            return fn;
        }
    }
    return -1;
}

/**
 * [start, end) ranges of comments and text literals in source order, scanned like the lexer in
 * src/parser.cpp: `//` to the line end, `/*` to the first `*\/` (or the end), `"` to the closing
 * quote with `\` escapes; a text literal never spans a line (E0007), so it stops at a newline.
 */
export function nonCode(text: string): Array<[number, number]> {
    const ranges: Array<[number, number]> = [];
    let i = 0;
    while (i < text.length) {
        const start = i;
        if (text.startsWith("//", i)) {
            const end = text.indexOf("\n", i);
            i = end < 0 ? text.length : end;
        } else if (text.startsWith("/*", i)) {
            const end = text.indexOf("*/", i + 2);
            i = end < 0 ? text.length : end + 2;
        } else if (text[i] === '"') {
            ++i;
            while (i < text.length && text[i] !== '"' && text[i] !== "\n" && text[i] !== "\r") {
                i += text[i] === "\\" && text[i + 1] !== "\n" && text[i + 1] !== "\r" ? 2 : 1;
            }
            if (text[i] === '"') {
                ++i;
            }
        } else {
            ++i;
            continue;
        }
        ranges.push([start, i]);
    }
    return ranges;
}

/** The nearest directory at or above `file`'s that holds clynx.toml or crux.toml, or undefined. */
export function projectRoot(file: string, exists: (p: string) => boolean = isFile): string | undefined {
    let directory = path.dirname(path.resolve(file));
    for (let depth = 0; depth < maxProjectDepth; ++depth) {
        if (exists(path.join(directory, "clynx.toml")) || exists(path.join(directory, "crux.toml"))) {
            return directory;
        }
        const parent = path.dirname(directory);
        if (parent === directory) {
            return undefined;
        }
        directory = parent;
    }
    return undefined;
}

/** The lens for `file` with contents `text`, or undefined (no main, no project). */
export function runTarget(file: string, text: string, exists?: (p: string) => boolean): RunTarget | undefined {
    const offset = findMain(text);
    if (offset < 0) {
        return undefined;
    }
    const root = projectRoot(file, exists);
    if (!root) {
        return undefined;
    }
    const relative = path.relative(root, path.resolve(file)).split(/[\\/]/);
    const kind = relative.length === 2 && relative[0] === "tests" ? "test" : "run";
    return { offset, kind, root };
}

function isFile(candidate: string): boolean {
    try {
        return fs.statSync(candidate).isFile();
    } catch {
        return false;
    }
}
