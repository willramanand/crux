// cruxc-internal helpers shared by host.cpp and tokens.cpp (the files that see cxf_abi.h).
#pragma once

#include "cxf_abi.h"

#include <string>

namespace crux {
struct Source;
}

namespace crux::frontend_cx {
// The CxfHost table every session gets.
CxfHost host_table();
// This thread's session for the stage hooks (opened on first use at the current ABI, closed at
// thread exit); null when the library refused it.
CxfSession* thread_session();
// CRUX_INTERNAL_FRONTEND_SELFTEST=ast (empty `which`): the AST importer accepts an exported
// sample and rejects one tampered view per bound; `ast:<case>` reports that case's E9000 on
// `source` (ast_import.cpp). False = the selftest failed.
bool ast_selftest(Source& source, const std::string& which);
} // namespace crux::frontend_cx
