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
    ServerOptions,
    TransportKind,
} from "vscode-languageclient/node";

let client: LanguageClient | undefined;
let output: vscode.LogOutputChannel | undefined;

export async function activate(context: vscode.ExtensionContext): Promise<void> {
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
    );
    await startServer();
}

export async function deactivate(): Promise<void> {
    await stopServer();
}

async function startServer(): Promise<void> {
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
        outputChannel: output,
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
            ? ["", ...(process.env.PATHEXT ?? ".EXE;.CMD;.BAT;.COM").split(";").filter(Boolean)]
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
    const choice = await vscode.window.showWarningMessage(message, "Open Settings");
    if (choice === "Open Settings") {
        await vscode.commands.executeCommand("workbench.action.openSettings", "crux.server");
    }
}
