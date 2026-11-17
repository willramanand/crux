// Unit tests for the rejected-IR report (src/ir_failure.cpp): verdict, excerpt, bounded dump.
#include "coval.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace {
void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
void write(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

void verdict() {
    using coval::llvm_rejected_ir;
    using coval::ProcessOutput;
    const std::string verifier =
        "error: invalid LLVM IR input: Instruction does not dominate all uses!\n";
    require(llvm_rejected_ir(ProcessOutput{1, "", verifier}), "verifier error is a rejection");
    require(llvm_rejected_ir(ProcessOutput{1, "", "m.ll:3:1: error: expected top-level entity\n"}),
            "parse error is a rejection");
    require(!llvm_rejected_ir(ProcessOutput{0, "", ""}), "success is no rejection");
    require(!llvm_rejected_ir(ProcessOutput{1, "", "warning: only a warning\n"}),
            "an error exit without an error line is no verdict");
    require(!llvm_rejected_ir(ProcessOutput{1, "", verifier + "PLEASE submit a bug report to x\n"}),
            "a crash is a toolchain failure, not a rejection");
    require(!llvm_rejected_ir(ProcessOutput{139, "", verifier}), "a signal exit is no verdict");
    require(!llvm_rejected_ir(ProcessOutput{-1073741819, "", verifier}),
            "a Windows exception exit is no verdict");
    require(!llvm_rejected_ir(ProcessOutput{127, "", ""}), "a launch failure is no verdict");
    require(!llvm_rejected_ir(ProcessOutput{
                1, "", "error: unable to open output file 'v.ll': 'Permission denied'\n"}),
            "an unwritable verify output is no verdict");
    require(llvm_rejected_ir(ProcessOutput{
                1, "",
                "C:/cache/unable to open output file/m.ll:3:1: error: expected top-level "
                "entity\nunable to open output file 'x'\n^\n"}),
            "a rejection whose path or echoed IR holds the phrase is still a rejection");
    require(llvm_rejected_ir(
                ProcessOutput{1, "",
                              "m.ll:2:9: error: use of undefined value '%x'\n"
                              "  call void @\"error: unable to open output file 'q'\"()\n"}),
            "echoed IR naming the output error mid-line is still a rejection");
}

void excerpt() {
    using coval::ir_error_excerpt;
    const std::string staged = "C:\\cache\\slot\\staging\\module.ll";
    auto text = ir_error_excerpt("note: first\n" + staged +
                                     ":3:1: error: expected top-level entity\nnext error: line\n",
                                 staged, "failed-module.ll");
    require(text == "failed-module.ll:3:1: error: expected top-level entity",
            "excerpt is the first error line with the dump name: " + text);
    // The generic spelling of the staged path is replaced too.
    text = ir_error_excerpt("C:/cache/slot/staging/module.ll:1:1: error: x\n", staged,
                            "failed-module.ll");
    require(text == "failed-module.ll:1:1: error: x", "generic staged path replaced: " + text);
    // Bytes outside printable ASCII become '?'; CR is dropped with the line end.
    text = ir_error_excerpt(std::string("error: \x1b[31mred\xc3\xa9\tx\r\n"), staged,
                            "failed-module.ll");
    require(text == "error: ?[31mred???x", "excerpt sanitized: " + text);
    // At most `limit` bytes.
    text = ir_error_excerpt("error: " + std::string(5000, 'a') + "\n", staged, "failed-module.ll");
    require(text.size() == 512, "excerpt capped at 512 bytes");
    text = ir_error_excerpt("error: abcdef\n", staged, "failed-module.ll", 9);
    require(text == "error: ab", "excerpt capped at the given limit: " + text);
    require(ir_error_excerpt("no errors here\n", staged, "failed-module.ll").empty(),
            "no error line, no excerpt");
}

void dump(const fs::path& root) {
    using coval::failed_ir_path;
    using coval::save_failed_ir;
    fs::remove_all(root);
    const auto slot = root / "slot", staging = slot / "staging";
    fs::create_directories(staging);
    const auto target = failed_ir_path(slot);
    require(target.parent_path() == slot && target.filename() == "failed-module.ll",
            "the dump is one fixed name inside the cache slot");

    // Within the cap: moved whole.
    const auto staged = staging / "module.ll";
    write(staged, "define void @f() {\n  ret void\n}\n");
    save_failed_ir(staged, target, 64);
    require(read(target) == "define void @f() {\n  ret void\n}\n", "small module saved whole");
    require(!fs::exists(staged), "small module moved, not copied");

    // Over the cap: the first `limit` bytes plus a marker, the staged file left for its scope.
    const std::string big(100, 'x');
    write(staged, big);
    save_failed_ir(staged, target, 40);
    require(read(target) == std::string(40, 'x') + "\n; coval: IR truncated at 40 of 100 bytes\n",
            "large module truncated with a marker: " + read(target));

    // A later dump replaces the earlier one: one dump per slot.
    write(staged, "second\n");
    save_failed_ir(staged, target, 64);
    require(read(target) == "second\n", "second dump replaces the first");
    size_t files = 0;
    for (const auto& entry : fs::directory_iterator(slot)) {
        files += entry.is_regular_file();
    }
    require(files == 1, "exactly one file in the slot after two dumps");
    fs::remove_all(root);
}

void fault_kinds() {
    using coval::IrFault;
    require(coval::ir_fault(std::string("ir-text")) == IrFault::Text, "ir-text");
    require(coval::ir_fault(std::string("ir-verify")) == IrFault::Verify, "ir-verify");
    require(coval::ir_fault(std::string("ir-type")) == IrFault::Type, "ir-type");
    require(coval::ir_fault(std::string("ir-width")) == IrFault::Width, "ir-width");
    require(coval::ir_fault(std::nullopt) == IrFault::None, "unset");
    require(coval::ir_fault(std::string("IR-TEXT")) == IrFault::None, "exact spelling only");
    std::string ir = "; module\n";
    coval::inject_ir_fault(ir, IrFault::None);
    require(ir == "; module\n", "no fault, no change");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) {
            throw std::runtime_error("usage: coval-ir-failure-tests WORK");
        }
        verdict();
        excerpt();
        dump(fs::path(argv[1]));
        fault_kinds();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "ir-failure: %s\n", error.what());
        return 1;
    }
    std::puts("ir-failure: ok");
    return 0;
}
