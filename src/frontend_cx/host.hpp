// cruxc-internal helpers shared by host.cpp and tokens.cpp (the files that see cxf_abi.h).
#pragma once

#include "cxf_abi.h"

namespace crux::frontend_cx {
// The CxfHost table every session gets.
CxfHost host_table();
// This thread's session for the stage hooks (opened on first use at the current ABI, closed at
// thread exit); null when the library refused it.
CxfSession* thread_session();
} // namespace crux::frontend_cx
