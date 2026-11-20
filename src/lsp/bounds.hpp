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
// `///` documentation per item (cut on a UTF-8 boundary + `...`).
constexpr size_t max_completion_items = 1000;
constexpr size_t max_completion_doc_bytes = 4096;
} // namespace crux::lsp
