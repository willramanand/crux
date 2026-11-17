#pragma once

#include "coval.hpp"

namespace coval::lowering {
// Textual LLVM IR helpers shared by every lowering file.
std::string number(Wide n);
std::string slot(int id);
std::string llvm_bytes(const std::string& bytes);
} // namespace coval::lowering
