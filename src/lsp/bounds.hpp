#pragma once
// Every input bound of the language server in one table (docs/LSP.md "Bounds").
#include "common.hpp"

namespace crux::lsp {
constexpr size_t max_message_bytes = size_t{16} * 1024 * 1024;
constexpr size_t max_header_bytes = 8192;
constexpr size_t max_document_bytes = size_t{4} * 1024 * 1024;
constexpr size_t max_open_documents = 256;
constexpr size_t max_open_bytes = size_t{64} * 1024 * 1024;
constexpr size_t max_content_changes = 1024;
constexpr size_t max_queued_bytes = size_t{64} * 1024 * 1024;
constexpr size_t max_remembered_cancellations = 4096;
constexpr size_t max_cancel_id_bytes = 256;
// Diagnostics per document before the E0002 cutoff note (editor-tooling-r3.md D204; the CLI
// keeps --error-limit, default 32).
constexpr size_t max_document_errors = 1000;
constexpr int exit_protocol_error = 2;
// Request params (server.cpp request table): LSP positions are uinteger, 0 .. 2^31 - 1; any
// other value, or a missing / mistyped field, is InvalidParams before a handler runs.
constexpr int64_t max_position_value = 2147483647;
// An unknown method name is echoed in its error at most this long.
constexpr size_t max_echoed_method_bytes = 128;
// Response caps (editor-tooling-r3.md "Security"): longer results are cut and the client is told
// (window/showMessage for lists, a note inside the hover).
constexpr size_t max_document_symbols = 1000; // nodes of the outline tree, module root included
constexpr size_t max_hover_bytes = size_t{64} * 1024;
// Completion (D232): items per list (more -> prefix matches first, cut, isIncomplete), and the
// `///` documentation per item (cut on a UTF-8 boundary + `...`). Hover and signatureHelp cut
// their `///` documentation at the same size (D234).
constexpr size_t max_completion_items = 1000;
constexpr size_t max_auto_import_items = 50;      // auto-import completion items per request (D254)
constexpr size_t max_call_hierarchy_calls = 1000; // incoming / outgoing call entries (D254)
constexpr size_t max_completion_doc_bytes = 4096;
// signatureHelp (D234): the label is cut on a UTF-8 boundary (+ `...`); parameters past the cut
// are dropped.
constexpr size_t max_signature_label_bytes = size_t{64} * 1024;
// foldingRange / selectionRange (D236): folding ranges per response (the first by start line),
// positions per selectionRange request (one result each, so more is InvalidParams), levels per
// selection chain (the innermost, then the whole document), and the work bound of the tolerant
// text scan (frames + segment cuts + tokens; the rest of the text stays unseen).
constexpr size_t max_folding_ranges = 5000;
constexpr size_t max_selection_positions = 256;
constexpr size_t max_selection_levels = 64;
constexpr size_t max_scan_items = size_t{2} * 1024 * 1024;
// workspace/didChangeWatchedFiles (editor-tooling-r3.md "Security"): more changes in one
// notification mark every document stale instead of being matched one by one.
constexpr size_t max_watched_changes = 10000;
// Workspace index (editor-tooling-r3.md R3c.3, "Security"): references per response and
// workspace/symbol results per response (more -> cut + window/showMessage), the workspace/symbol
// query (longer -> InvalidParams), and workspace folders the server indexes (more -> the first
// ones + window/showMessage). D246: the background refresh starts this long after the last
// change it would read.
constexpr size_t max_references = 100000;
constexpr size_t max_workspace_symbols = 1000;
constexpr size_t max_workspace_query_bytes = 256;
constexpr size_t max_workspace_folders = 64;
// Rename (R3c.4, D250): newName longer than this is InvalidParams; a rename that would edit more
// sites than max_rename_edits is refused whole (a cut rename would leave the code broken).
constexpr size_t max_rename_name_bytes = 256;
constexpr size_t max_rename_edits = 100000;
// Semantic tokens (R3c.5): tokens per full / delta / range answer (more -> cut + showMessage);
// a range request reads only the tokens inside its range (positions bounded by ParamShape::Range).
constexpr size_t max_semantic_tokens = 200000;
// Inlay hints (R3c.5 slice 2): hints per answer (more -> cut + showMessage); a request reads only
// its range (positions bounded by ParamShape::Range).
constexpr size_t max_inlay_hints = 5000;
constexpr auto workspace_debounce = std::chrono::milliseconds(200);
// D212: a document made stale by another document's change waits this long after the last such
// change before its background analysis starts; its own edits and requests never wait.
constexpr auto dependent_debounce = std::chrono::milliseconds(200);
} // namespace crux::lsp
