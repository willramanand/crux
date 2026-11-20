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
} // namespace crux::lsp
