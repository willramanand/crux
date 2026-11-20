//! Zed extension for Crux.
//!
//! Syntax (highlighting, brackets, indentation, outline) comes from the tree-sitter grammar
//! declared in `extension.toml`. Language intelligence comes only from the project CLI's
//! language server, `crux lsp`, which this extension starts when `crux` is on the
//! worktree's PATH. The extension contains no language logic of its own.

use zed_extension_api::{self as zed, LanguageServerId, Result};

const SERVER_BINARY: &str = "crux";

struct CruxExtension;

impl zed::Extension for CruxExtension {
    fn new() -> Self {
        CruxExtension
    }

    fn language_server_command(
        &mut self,
        _language_server_id: &LanguageServerId,
        worktree: &zed::Worktree,
    ) -> Result<zed::Command> {
        let command = worktree.which(SERVER_BINARY).ok_or_else(|| {
            format!(
                "Crux language server unavailable: `{SERVER_BINARY}` was not found on PATH. \
                 Install the Crux toolchain (which provides `{SERVER_BINARY} lsp`) and make sure \
                 it is on PATH for this worktree. Syntax highlighting works without it."
            )
        })?;
        Ok(zed::Command {
            command,
            args: vec!["lsp".to_string()],
            env: worktree.shell_env(),
        })
    }
}

zed::register_extension!(CruxExtension);
