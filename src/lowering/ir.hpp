#pragma once

#include "crux.hpp"

namespace crux::lowering {
// Textual LLVM IR helpers shared by every lowering file.
std::string number(Wide n);
std::string slot(int id);
std::string llvm_bytes(const std::string& bytes);
} // namespace crux::lowering
