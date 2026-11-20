// Host integration test: launch a real VS Code (downloaded by @vscode/test-electron into
// .vscode-test/) with this extension and check language registration plus the server-failure
// paths. Run after `npm run compile`: `npm run test:host`.
//   missing  - crux.server.path names no file: one warning, no client start.
//   exits    - the server executable exits at once (no `lsp` subcommand): one warning, no restart loop.

import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { runTests } from "@vscode/test-electron";

const here = path.dirname(fileURLToPath(import.meta.url));
const extensionDevelopmentPath = path.resolve(here, "..", "..");
const extensionTestsPath = path.join(here, "suite.cjs");

// An executable that exits non-zero at once when given `lsp`.
const exitsAtOnce =
    process.platform === "win32" ? path.join(process.env.SystemRoot ?? "C:\\Windows", "System32", "where.exe") : "/bin/false";

const scenarios = {
    missing: path.join(os.tmpdir(), "crux-definitely-missing", "crux"),
    exits: exitsAtOnce,
};

let failed = false;
for (const [name, serverPath] of Object.entries(scenarios)) {
    const workspace = fs.mkdtempSync(path.join(os.tmpdir(), `crux-host-${name}-`));
    fs.mkdirSync(path.join(workspace, ".vscode"));
    fs.writeFileSync(
        path.join(workspace, ".vscode", "settings.json"),
        JSON.stringify({ "crux.server.path": serverPath }, null, 2),
    );
    fs.writeFileSync(path.join(workspace, "main.cx"), "module main;\n\nfn main(): i32 {\n    return 0;\n}\n");
    const userData = fs.mkdtempSync(path.join(os.tmpdir(), "crux-host-user-"));
    try {
        await runTests({
            extensionDevelopmentPath,
            extensionTestsPath,
            extensionTestsEnv: { CRUX_HOST_SCENARIO: name, CRUX_HOST_WORKSPACE: workspace },
            launchArgs: [
                workspace,
                "--disable-extensions",
                "--disable-workspace-trust",
                "--skip-welcome",
                "--user-data-dir",
                userData,
            ],
        });
        console.log(`host scenario ${name}: PASS`);
    } catch (error) {
        console.log(`host scenario ${name}: FAIL (${error})`);
        failed = true;
    } finally {
        fs.rmSync(workspace, { recursive: true, force: true });
        fs.rmSync(userData, { recursive: true, force: true });
    }
}
process.exit(failed ? 1 : 0);
