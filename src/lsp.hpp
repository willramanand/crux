#pragma once
// Crux language server (stdio LSP). Shares the compiler frontend for analysis and
// the formatter; never generates code, links, fetches dependencies or runs recipes.
namespace crux::lsp {
int run_language_server(int argc, char** argv);
} // namespace crux::lsp
