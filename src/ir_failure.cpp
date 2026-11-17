#include "coval.hpp"

#include <algorithm>
#include <fstream>

namespace coval {
namespace {
// Each line of `text`, without its line end.
template <class F> void each_line(const std::string& text, F visit) {
    size_t start = 0;
    while (start < text.size()) {
        auto end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        auto line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (visit(line)) {
            return;
        }
        start = end + 1;
    }
}
void replace_all(std::string& text, const std::string& from, const std::string& to) {
    if (from.empty()) {
        return;
    }
    for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
}
} // namespace

IrFault ir_fault(const std::optional<std::string>& value) {
    if (value == "ir-text") {
        return IrFault::Text;
    }
    if (value == "ir-verify") {
        return IrFault::Verify;
    }
    if (value == "ir-type") {
        return IrFault::Type;
    }
    if (value == "ir-width") {
        return IrFault::Width;
    }
    return IrFault::None;
}
void inject_ir_fault(std::string& ir, IrFault fault) {
    if (fault == IrFault::Text) {
        ir += "coval_internal_ir_fault ir-text\n";
    } else if (fault == IrFault::Verify) {
        // Parses, but the verifier rejects it: %a uses %b before its definition.
        ir += "define internal void @coval.fault() {\n"
              "entry:\n"
              "  %a = add i32 %b, 1\n"
              "  %b = add i32 0, 1\n"
              "  ret void\n"
              "}\n";
    }
}
bool llvm_rejected_ir(const ProcessOutput& verify) {
    // 1 is clang's ordinary error exit. A crash can also exit 1 (the Windows driver maps
    // abnormal termination to 1), so LLVM's crash banner rules a verdict out. So does an
    // output the driver could not open: that error says nothing about the module. It is
    // matched only as a whole diagnostic line, so a path or echoed IR that merely contains
    // the phrase cannot turn a real rejection into no verdict.
    if (verify.exit_code != 1 ||
        verify.err.find("PLEASE submit a bug report") != std::string::npos) {
        return false;
    }
    static const std::string unopened = "error: unable to open output file '";
    bool error = false;
    bool output_failed = false;
    each_line(verify.err, [&](const std::string& line) {
        if (line.compare(0, unopened.size(), unopened) == 0) {
            output_failed = true;
            return true;
        }
        error = error || line.find("error:") != std::string::npos;
        return false;
    });
    return error && !output_failed;
}
std::string ir_error_excerpt(const std::string& diagnostics, const std::string& staged,
                             const std::string& dump_name, size_t limit) {
    std::string excerpt;
    each_line(diagnostics, [&](const std::string& line) {
        if (line.find("error:") == std::string::npos) {
            return false;
        }
        excerpt = line;
        return true;
    });
    replace_all(excerpt, staged, dump_name);
    auto generic = staged;
    std::replace(generic.begin(), generic.end(), '\\', '/');
    replace_all(excerpt, generic, dump_name);
    for (auto& c : excerpt) {
        auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte > 0x7e) {
            c = '?';
        }
    }
    if (excerpt.size() > limit) {
        excerpt.resize(limit);
    }
    return excerpt;
}
std::filesystem::path failed_ir_path(const std::filesystem::path& slot) {
    return slot / "failed-module.ll";
}
void save_failed_ir(const std::filesystem::path& staged, const std::filesystem::path& dump,
                    uintmax_t limit) {
    const auto size = std::filesystem::file_size(staged);
    if (size <= limit) {
        publish_file(staged, dump);
        return;
    }
    // Only the first `limit` bytes are ever read.
    std::ifstream in(staged, std::ios::binary);
    std::string head(static_cast<size_t>(limit), '\0');
    in.read(head.data(), static_cast<std::streamsize>(limit));
    head.resize(static_cast<size_t>(in.gcount()));
    replace_file(dump, head + "\n; coval: IR truncated at " + std::to_string(limit) + " of " +
                           std::to_string(size) + " bytes\n");
}
} // namespace coval
