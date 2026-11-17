#pragma once

#include "coval.hpp"

namespace coval::lowering {
// Textual LLVM IR helpers shared by every lowering file.
std::string number(Wide n);
std::string slot(int id);
std::string llvm_bytes(const std::string& bytes);

// Entry-block allocas of the function being emitted. Lowering asks for a slot where it
// first needs one; the frame text is placed between `entry:` and the body when the
// function closes, so every slot dominates its uses without a prediction pass.
class Frame {
  public:
    // Declares `name` as an alloca of `type` once; later requests return the same name.
    std::string slot(const std::string& name, const std::string& type);
    // An i1 drop flag that starts false.
    std::string flag(const std::string& name);
    // Any other entry-block instruction, such as a parameter spill.
    void line(const std::string& text);
    // The collected prologue; the frame is empty again afterwards.
    std::string take();

  private:
    std::ostringstream text;
    std::set<std::string> names;
};
} // namespace coval::lowering
