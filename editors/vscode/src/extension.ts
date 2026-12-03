// Crux VS Code extension: registers the language (syntax comes from the TextMate grammar and
// language-configuration.json) and starts `crux lsp` over stdio when it is available.
// All language intelligence lives in the server; this file launches it and adds the run / test
// code lens (D265), which shells out to `crux run` / `crux test` as a task.

import * as fs from "node:fs";
import * as path from "node:path";
import * as vscode from "vscode";
import {
    CloseAction,
    ErrorAction,
    LanguageClient,
    LanguageClientOptions,
    RevealOutputChannelOn,
    ServerOptions,
    TransportKind,
} from "vscode-languageclient/node";
import { projectRoot, runTarget } from "./runnables";

let client: LanguageClient | undefined;
let output: vscode.LogOutputChannel | undefined;
const notifications: string[] = [];

/** Returned by activate() so the host integration test (test/host) can observe warnings. */
export interface CruxApi {
    readonly notifications: readonly string[];
}

export async function activate(context: vscode.ExtensionContext): Promise<CruxApi> {
    output = vscode.window.createOutputChannel("Clynx", { log: true });
    context.subscriptions.push(output);
    const manifestWatcher = vscode.workspace.createFileSystemWatcher("**/{clynx,crux}.toml", false, true, false);
    context.subscriptions.push(
        vscode.workspace.onDidChangeConfiguration(async (event) => {
            if (event.affectsConfiguration("crux.server")) {
                await stopServer();
                await startServer();
            }
        }),
        vscode.commands.registerCommand("crux.restartServer", async () => {
            await stopServer();
            await startServer();
        }),
        vscode.workspace.onDidGrantWorkspaceTrust(async () => {
            await stopServer();
            await startServer();
            lensChanged.fire();
        }),
        lensChanged,
        manifestWatcher,
        // A new / removed crux.toml changes which files have a lens (projectRoot).
        manifestWatcher.onDidCreate(() => lensChanged.fire()),
        manifestWatcher.onDidDelete(() => lensChanged.fire()),
        vscode.workspace.onDidChangeConfiguration((event) => {
            if (event.affectsConfiguration("crux.codeLens")) {
                lensChanged.fire();
            }
        }),
        vscode.languages.registerCodeLensProvider({ language: "crux" }, { provideCodeLenses, onDidChangeCodeLenses: lensChanged.event }),
        vscode.commands.registerCommand("crux.run", (root?: unknown) => runTask("run", root)),
        vscode.commands.registerCommand("crux.test", (root?: unknown) => runTask("test", root)),
    );
    await startServer();
    return { notifications };
}

export async function deactivate(): Promise<void> {
    await stopServer();
}

// Run / test code lens (D265): `Run` above the free `fn main` of a project file, `Test` when the
// file is one of the project's tests/*.cx programs. The lens runs `crux run` / `crux test` as a
// task in the project directory; no LSP command runner.
const lensChanged = new vscode.EventEmitter<void>();

function provideCodeLenses(document: vscode.TextDocument): vscode.CodeLens[] {
    if (!vscode.workspace.isTrusted || document.uri.scheme !== "file" ||
        !vscode.workspace.getConfiguration("crux.codeLens").get<boolean>("enabled", true)) {
        return [];
    }
    const target = runTarget(document.uri.fsPath, document.getText());
    if (!target) {
        return [];
    }
    const at = document.positionAt(target.offset);
    const range = new vscode.Range(at, at);
    const title = target.kind === "test" ? "$(beaker) Test" : "$(play) Run";
    return [new vscode.CodeLens(range, { title, command: `crux.${target.kind}`, arguments: [target.root] })];
}

/** `crux run` / `crux test` as a task; `root` from the lens, else the active file's project. */
async function runTask(kind: "run" | "test", root?: unknown): Promise<void> {
    if (!vscode.workspace.isTrusted) {
        void vscode.window.showWarningMessage("Crux: run / test needs a trusted workspace.");
        return;
    }
    let directory = typeof root === "string" ? root : undefined;
    const active = vscode.window.activeTextEditor?.document;
    if (!directory && active?.uri.scheme === "file") {
        directory = projectRoot(active.uri.fsPath);
    }
    // Only a directory that holds clynx.toml or crux.toml (a command argument is caller input).
    if (!directory || !path.isAbsolute(directory) ||
        (!isFile(path.join(directory, "clynx.toml")) && !isFile(path.join(directory, "crux.toml")))) {
        void vscode.window.showWarningMessage("Clynx: no clynx.toml or crux.toml found for this file.");
        return;
    }
    const configured = vscode.workspace.getConfiguration("crux.server").get<string>("path", "crux").trim();
    const command = configured && configured !== "crux"
        ? resolveExecutable(configured)
        : (resolveExecutable("clynx") ?? resolveExecutable("crux"));
    if (!command) {
        void vscode.window.showWarningMessage(`Clynx: '${configured || "clynx"}' not found; set 'crux.server.path'.`);
        return;
    }
    const folder = vscode.workspace.getWorkspaceFolder(vscode.Uri.file(directory)) ?? vscode.TaskScope.Workspace;
    const task = new vscode.Task(
        { type: "crux", command: kind },
        folder,
        `crux ${kind}`,
        "crux",
        new vscode.ProcessExecution(command, [kind], { cwd: directory }),
    );
    task.presentationOptions = { reveal: vscode.TaskRevealKind.Always, clear: true };
    await vscode.tasks.executeTask(task);
}

function inlayHintSettings(): Record<string, boolean> {
    const hints = vscode.workspace.getConfiguration("crux.inlayHints");
    return {
        bindingTypes: hints.get<boolean>("bindingTypes", true),
        parameterNames: hints.get<boolean>("parameterNames", true),
        borrowSources: hints.get<boolean>("borrowSources", true),
        moves: hints.get<boolean>("moves", true),
    };
}

async function startServer(): Promise<void> {
    // Restricted Mode: syntax features only; never run an executable for an untrusted folder.
    if (!vscode.workspace.isTrusted) {
        log("workspace not trusted; language server not started");
        return;
    }
    const config = vscode.workspace.getConfiguration("crux.server");
    if (!config.get<boolean>("enabled", true)) {
        log("language server disabled (crux.server.enabled = false)");
        return;
    }
    const configured = config.get<string>("path", "crux").trim();
    const command = configured && configured !== "crux"
        ? resolveExecutable(configured)
        : (resolveExecutable("clynx") ?? resolveExecutable("crux"));
    if (!command) {
        log(`'${configured || "clynx"}' not found; syntax highlighting only`);
        void warn(
            `Clynx language server not found ('${configured || "clynx"}'). Syntax highlighting still works. ` +
                "Install the Clynx toolchain or set 'crux.server.path'.",
        );
        return;
    }

    const serverOptions: ServerOptions = {
        command,
        args: ["lsp"],
        transport: TransportKind.stdio,
    };
    let warned = false;
    const clientOptions: LanguageClientOptions = {
        documentSelector: [{ language: "crux" }],
        // Inlay hint switches (D221): sent at start, then on every change of the `crux`
        // section as workspace/didChangeConfiguration `{ crux: { inlayHints: {...} } }`.
        initializationOptions: { crux: { inlayHints: inlayHintSettings() } },
        synchronize: { configurationSection: "crux" },
        outputChannel: output,
        // Failures are reported once by this extension, not by client popups.
        revealOutputChannelOn: RevealOutputChannelOn.Never,
        initializationFailedHandler: () => false,
        // A `crux` without the `lsp` subcommand exits at once; never restart-loop on it.
        errorHandler: {
            error: () => ({ action: ErrorAction.Shutdown, handled: true }),
            closed: () => {
                if (!warned) {
                    warned = true;
                    void warn(
                        `Crux language server ('${command} lsp') stopped. Syntax highlighting still works. ` +
                            "See the 'Crux' output channel; run 'Crux: Restart Language Server' to retry.",
                    );
                }
                return { action: CloseAction.DoNotRestart, handled: true };
            },
        },
    };

    client = new LanguageClient("crux", "Clynx Language Server", serverOptions, clientOptions);
    try {
        await client.start();
        log(`started '${command} lsp'`);
    } catch (error) {
        log(`failed to start '${command} lsp': ${String(error)}`);
        client = undefined;
        if (!warned) {
            warned = true;
            void warn(`Could not start the Crux language server ('${command} lsp'). Syntax highlighting still works.`);
        }
    }
}

async function stopServer(): Promise<void> {
    const running = client;
    client = undefined;
    if (running) {
        try {
            await running.stop();
        } catch {
            // Already stopped or never started.
        }
    }
}

/** Resolve a configured path or bare command name to an existing file, or undefined. */
function resolveExecutable(configured: string): string | undefined {
    const expanded = configured.startsWith("~")
        ? path.join(process.env.HOME ?? process.env.USERPROFILE ?? "", configured.slice(1))
        : configured;
    const extensions =
        process.platform === "win32"
            ? // The server is spawned without a shell, so .cmd/.bat cannot start; the bare name comes
              // last so an extensionless `crux` never beats crux.exe.
              [
                  ...(process.env.PATHEXT ?? ".EXE;.COM")
                      .split(";")
                      .filter((ext) => ext && ![".CMD", ".BAT"].includes(ext.toUpperCase())),
                  "",
              ]
            : [""];
    const candidates = (base: string) => extensions.map((ext) => base + ext);

    if (path.isAbsolute(expanded) || expanded.includes("/") || expanded.includes("\\")) {
        const folder = vscode.workspace.workspaceFolders?.[0]?.uri.fsPath;
        const base = path.isAbsolute(expanded) || !folder ? expanded : path.join(folder, expanded);
        return candidates(base).find(isFile);
    }
    for (const dir of (process.env.PATH ?? "").split(path.delimiter)) {
        if (!dir) {
            continue;
        }
        const found = candidates(path.join(dir, expanded)).find(isFile);
        if (found) {
            return found;
        }
    }
    return undefined;
}

function isFile(candidate: string): boolean {
    try {
        return fs.statSync(candidate).isFile();
    } catch {
        return false;
    }
}

function log(message: string): void {
    output?.info(message);
}

async function warn(message: string): Promise<void> {
    notifications.push(message);
    const choice = await vscode.window.showWarningMessage(message, "Open Settings");
    if (choice === "Open Settings") {
        await vscode.commands.executeCommand("workbench.action.openSettings", "crux.server");
    }
}
