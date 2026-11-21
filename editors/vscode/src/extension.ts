// Crux VS Code extension: registers the language (syntax comes from the TextMate grammar and
// language-configuration.json) and starts `crux lsp` over stdio when it is available.
// All language intelligence lives in the server; this file only launches it.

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

let client: LanguageClient | undefined;
let output: vscode.LogOutputChannel | undefined;
const notifications: string[] = [];

/** Returned by activate() so the host integration test (test/host) can observe warnings. */
export interface CruxApi {
    readonly notifications: readonly string[];
}

export async function activate(context: vscode.ExtensionContext): Promise<CruxApi> {
    output = vscode.window.createOutputChannel("Crux", { log: true });
    context.subscriptions.push(output);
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
        }),
    );
    await startServer();
    return { notifications };
}

export async function deactivate(): Promise<void> {
    await stopServer();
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
    const configured = config.get<string>("path", "crux").trim() || "crux";
    const command = resolveExecutable(configured);
    if (!command) {
        log(`'${configured}' not found; syntax highlighting only`);
        void warn(
            `Crux language server not found ('${configured}'). Syntax highlighting still works. ` +
                "Install the Crux toolchain or set 'crux.server.path'.",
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

    client = new LanguageClient("crux", "Crux Language Server", serverOptions, clientOptions);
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
