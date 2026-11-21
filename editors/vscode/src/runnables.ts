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
 * annotations such as `@target::os("linux")` and modifiers such as `pub`), skipping `//` lines and
 * block comments. -1 when there is none.
 */
export function findMain(text: string): number {
    if (text.length > maxLensDocument) {
        return -1;
    }
    const pattern =
        /^([ \t]*(?:@[A-Za-z_][\w:]*(?:\([^)\n]*\))?[ \t]+)*(?:(?:pub|export|inline|noinline|unsafe|async)[ \t]+)*)fn[ \t]+main[ \t]*\(/gm;
    for (const match of text.matchAll(pattern)) {
        const start = match.index ?? 0;
        if (!insideBlockComment(text, start)) {
            return start + match[1].length;
        }
    }
    return -1;
}

function insideBlockComment(text: string, offset: number): boolean {
    const open = text.lastIndexOf("/*", offset);
    if (open < 0) {
        return false;
    }
    const close = text.lastIndexOf("*/", offset);
    return close < open;
}

/** The nearest directory at or above `file`'s that holds crux.toml, or undefined. */
export function projectRoot(file: string, exists: (p: string) => boolean = isFile): string | undefined {
    let directory = path.dirname(path.resolve(file));
    for (let depth = 0; depth < maxProjectDepth; ++depth) {
        if (exists(path.join(directory, "crux.toml"))) {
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
