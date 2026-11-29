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
// CRUX_INTERNAL_FRONTEND_SELFTEST=resolve: the cxf_resolve facts bounds (resolve.cpp).
bool resolve_selftest();
// CRUX_INTERNAL_FRONTEND_SELFTEST=load: the cxf_load walk over a fake host, its load-facts and
// reply bounds (resolve.cpp, P3.3b).
bool load_selftest();
// CRUX_INTERNAL_FRONTEND_SELFTEST=check: the cxf_check facts + arena bounds (check.cpp).
bool check_selftest();
// CRUX_INTERNAL_FRONTEND_SELFTEST=borrow: the cxf_borrow facts bounds (borrow.cpp, P3.5 B0).
bool borrow_selftest();
// CRUX_INTERNAL_FRONTEND_SELFTEST=parse: the cxf_parse bounds (ast_import.cpp).
bool parse_selftest();
// CRUX_INTERNAL_FRONTEND_SELFTEST=parse-bench: C++ vs Crux parse throughput over the
// CRUX_INTERNAL_PARSE_BENCH file list.
bool parse_bench();
} // namespace crux::frontend_cx
