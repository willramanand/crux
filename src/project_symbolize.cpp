// H1.6 (D85, D86, D519-D525): out-of-process symbolization of a Crux panic trace. The program
// prints `crux-trace build-id=<hex>` + `crux-frame <n> 0x<image-relative return address>` after
// the panic line (runtime/panic.c); this rewrites each frame line through llvm-symbolizer
// (argv spawn, never a shell) into `  #<n> <function> at <file:line:col>`.
//
// Trust (docs/audits/2026-11-21-h1-security.md): the log, the executable and the symbolizer's
// output are all untrusted bytes. Every count is bounded (symbolize_limits), every read is
// bounds-checked, and any failure leaves the log as it was plus a warning. The pure parts
// (scan_trace, rewrite_trace, executable_build_id) are what tests/fuzz/fuzz_symbolize.cpp fuzzes.
#include "config.hpp"
#include "crux.hpp"
#include "project.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <string_view>

namespace crux::project {
namespace {
std::string_view trimmed(std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.remove_suffix(1);
    }
    return line;
}
bool all_digits(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    for (char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}
bool all_hex(std::string_view text) {
    for (char c : text) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}
// `crux-frame <n> 0x<hex>` (line already trimmed and within max_line).
bool parse_frame(std::string_view line, TraceFrame& frame) {
    constexpr std::string_view prefix = "crux-frame ";
    if (!line.starts_with(prefix)) {
        return false;
    }
    line.remove_prefix(prefix.size());
    const auto space = line.find(' ');
    if (space == std::string_view::npos || space > 9 || !all_digits(line.substr(0, space))) {
        return false;
    }
    unsigned index = 0;
    const auto digits = line.substr(0, space);
    std::from_chars(digits.data(), digits.data() + digits.size(), index);
    auto hex = line.substr(space + 1);
    if (!hex.starts_with("0x") || hex.size() < 3 || hex.size() > 18) {
        return false;
    }
    hex.remove_prefix(2);
    unsigned long long value = 0;
    const auto [end, error] = std::from_chars(hex.data(), hex.data() + hex.size(), value, 16);
    if (error != std::errc() || end != hex.data() + hex.size() || value == 0) {
        return false;
    }
    frame.index = index;
    frame.address = value;
    return true;
}
// DWARF and the ELF symbol table carry the linkage name: `crux_fn_p_<hash>.<module>$<fn>` in a
// package, `crux_fn_<module>$<fn>` outside one (PDB the short one): show `<module>::<fn>`.
std::string display_name(std::string_view name) {
    constexpr std::string_view package_prefix = "crux_fn_p_";
    constexpr std::string_view prefix = "crux_fn_";
    const auto dot = name.find('.');
    std::string_view rest;
    if (name.starts_with(package_prefix) && dot != std::string_view::npos) {
        rest = name.substr(dot + 1);
    } else if (name.starts_with(prefix) && name.find('$') != std::string_view::npos) {
        rest = name.substr(prefix.size());
    } else {
        return std::string(name);
    }
    std::string shown;
    for (char c : rest) {
        shown += c == '$' ? std::string("::") : std::string(1, c);
    }
    return shown;
}
// `file:line:col` -> line == 0 (compiler-generated code: no source line to show).
bool line_zero(std::string_view location) {
    const auto col = location.rfind(':');
    if (col == std::string_view::npos || col == 0) {
        return false;
    }
    const auto line = location.rfind(':', col - 1);
    return line != std::string_view::npos && location.substr(line + 1, col - line - 1) == "0";
}
// Little-endian reads with bounds checks: `image` is an untrusted file.
struct Reader {
    std::string_view bytes;
    bool fits(uint64_t offset, uint64_t size) const {
        return offset <= bytes.size() && size <= bytes.size() - offset;
    }
    uint64_t number(uint64_t offset, unsigned size) const {
        uint64_t value = 0;
        for (unsigned i = 0; i < size; ++i) {
            value |= uint64_t{static_cast<unsigned char>(bytes[offset + i])} << (8 * i);
        }
        return value;
    }
};
std::string hex_of(std::string_view bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    for (char c : bytes) {
        const auto byte = static_cast<unsigned char>(c);
        text += digits[byte >> 4];
        text += digits[byte & 15];
    }
    return text;
}
std::string pe_build_id(const Reader& r) {
    if (!r.fits(0x3c, 4)) {
        return {};
    }
    const auto nt = r.number(0x3c, 4);
    if (!r.fits(nt, 24) || r.bytes.substr(nt, 4) != std::string_view("PE\0\0", 4)) {
        return {};
    }
    const auto sections = r.number(nt + 6, 2), optional_size = r.number(nt + 20, 2);
    const auto stamp = r.bytes.substr(nt + 8, 4);
    const auto optional = nt + 24;
    if (!r.fits(optional, optional_size) || optional_size < 2) {
        return {};
    }
    const auto magic = r.number(optional, 2);
    const uint64_t directories = magic == 0x20b ? 112 : magic == 0x10b ? 96 : 0;
    // Data directories are 8 bytes each: debug = entry 6 (offset 48), 7 entries needed (56).
    constexpr uint64_t debug_entry = 48, through_debug = 56;
    if (directories == 0 || optional_size < directories + through_debug || optional_size < 60) {
        return {};
    }
    const auto image_size = r.bytes.substr(optional + 56, 4);
    const auto debug_rva = r.number(optional + directories + debug_entry, 4),
               debug_size = r.number(optional + directories + debug_entry + 4, 4);
    // Debug directory RVA -> file offset through the section table.
    uint64_t debug_offset = 0;
    bool mapped = false;
    const auto table = optional + optional_size;
    for (uint64_t i = 0; i < sections && i < 96 && debug_rva && debug_size; ++i) {
        const auto at = table + i * 40;
        if (!r.fits(at, 40)) {
            break;
        }
        const auto address = r.number(at + 12, 4), raw_size = r.number(at + 16, 4),
                   raw = r.number(at + 20, 4);
        if (debug_rva >= address && debug_rva - address < raw_size) {
            debug_offset = raw + (debug_rva - address);
            mapped = true;
            break;
        }
    }
    for (uint64_t i = 0; mapped && i < debug_size / 28 && i < 64; ++i) {
        const auto entry = debug_offset + i * 28;
        if (!r.fits(entry, 28)) {
            break;
        }
        const auto type = r.number(entry + 12, 4), size = r.number(entry + 16, 4),
                   rva = r.number(entry + 20, 4), raw = r.number(entry + 24, 4);
        // IMAGE_DEBUG_TYPE_CODEVIEW (2) with an RSDS record: GUID + age, as stored.
        if (type == 2 && rva && size >= 24 && r.fits(raw, 24) && r.bytes.substr(raw, 4) == "RSDS") {
            return hex_of(r.bytes.substr(raw + 4, 20));
        }
    }
    return hex_of(std::string(stamp) + std::string(image_size));
}
std::string elf_build_id(const Reader& r) {
    // ELF64 little-endian only (the hosts Crux targets); anything else = unknown.
    if (!r.fits(0, 64) || r.bytes[4] != 2 || r.bytes[5] != 1) {
        return {};
    }
    const auto phoff = r.number(0x20, 8), entsize = r.number(0x36, 2), count = r.number(0x38, 2);
    if (entsize < 56) {
        return {};
    }
    for (uint64_t i = 0; i < count; ++i) {
        if (phoff > r.bytes.size() || i > (r.bytes.size() - phoff) / entsize) {
            break;
        }
        const auto at = phoff + i * entsize;
        if (!r.fits(at, 56) || r.number(at, 4) != 4) { // PT_NOTE
            continue;
        }
        auto note = r.number(at + 8, 8);
        const auto size = r.number(at + 32, 8);
        if (!r.fits(note, size)) {
            continue;
        }
        const auto limit = note + size;
        while (limit - note >= 12) {
            const auto name_size = r.number(note, 4), desc_size = r.number(note + 4, 4),
                       type = r.number(note + 8, 4);
            const auto name = note + 12, desc = name + ((name_size + 3) & ~uint64_t{3});
            if (desc > limit || desc_size > limit - desc) {
                break;
            }
            if (type == 3 && name_size == 4 &&
                r.bytes.substr(name, 4) == std::string_view("GNU\0", 4)) {
                return hex_of(r.bytes.substr(desc, desc_size));
            }
            const auto next = desc + ((desc_size + 3) & ~uint64_t{3});
            if (next > limit) {
                break;
            }
            note = next;
        }
    }
    return {};
}
std::string read_image(const fs::path& path) {
    std::error_code error;
    const auto size = fs::file_size(path, error);
    if (error || size > symbolize_limits::image) {
        return {};
    }
    std::ifstream in(path, std::ios::binary);
    std::string bytes(static_cast<size_t>(size), '\0');
    in.read(bytes.data(), static_cast<std::streamsize>(size));
    if (static_cast<uint64_t>(in.gcount()) != size) {
        return {};
    }
    return bytes;
}
} // namespace

TraceScan scan_trace(std::string_view log) {
    TraceScan scan;
    size_t start = 0;
    while (start < log.size()) {
        auto end = log.find('\n', start);
        const size_t next = end == std::string_view::npos ? log.size() : end + 1;
        if (end == std::string_view::npos) {
            end = log.size();
        }
        auto content = end - start;
        const bool crlf = content > 0 && log[end - 1] == '\r';
        const auto line = trimmed(log.substr(start, content));
        if (line.size() <= symbolize_limits::line) {
            constexpr std::string_view header = "crux-trace build-id=";
            TraceFrame frame{start, next, crlf ? "\r\n" : (next > end ? "\n" : ""), 0, 0};
            if (line.starts_with(header)) {
                const auto id = line.substr(header.size());
                if (id.size() <= 128 && all_hex(id) &&
                    scan.build_ids.size() < symbolize_limits::frames) {
                    scan.build_ids.emplace_back(id);
                }
            } else if (parse_frame(line, frame)) {
                if (scan.frames.size() < symbolize_limits::frames) {
                    scan.frames.push_back(frame);
                } else {
                    scan.over_frames = true;
                }
            }
        }
        start = next;
    }
    return scan;
}

std::string rewrite_trace(std::string_view log, const TraceScan& scan,
                          std::string_view symbolizer_output, bool& resolved) {
    resolved = false;
    // LLVM output style: per address, (function, file:line:col) pairs (inlined frames first),
    // then a blank line.
    std::vector<std::vector<std::pair<std::string_view, std::string_view>>> blocks(1);
    size_t start = 0;
    while (start < symbolizer_output.size() && blocks.size() <= scan.frames.size()) {
        const auto end = symbolizer_output.find('\n', start);
        const auto line = trimmed(symbolizer_output.substr(
            start, end == std::string_view::npos ? std::string_view::npos : end - start));
        start = end == std::string_view::npos ? symbolizer_output.size() : end + 1;
        if (line.empty()) {
            if (!blocks.back().empty()) {
                blocks.emplace_back();
            }
            continue;
        }
        std::string_view location;
        if (start < symbolizer_output.size()) {
            const auto after = symbolizer_output.find('\n', start);
            location = trimmed(symbolizer_output.substr(
                start, after == std::string_view::npos ? std::string_view::npos : after - start));
            start = after == std::string_view::npos ? symbolizer_output.size() : after + 1;
        }
        if (blocks.back().size() < symbolize_limits::inlined) {
            blocks.back().emplace_back(line, location);
        }
    }
    std::string rewritten;
    size_t copied = 0, number = 0;
    bool stopped = false, located = false;
    for (size_t f = 0; f < scan.frames.size(); ++f) {
        const auto& frame = scan.frames[f];
        if (frame.index == 0) { // a new trace: numbering restarts, main not seen yet
            number = 0;
            stopped = false;
        }
        rewritten.append(log.substr(copied, frame.begin - copied));
        copied = frame.begin;
        if (f >= blocks.size()) {
            continue; // no symbolizer answer: the raw line stays
        }
        std::string text;
        bool known = false, entry = false;
        for (const auto& [function, location] : blocks[f]) {
            if (function == "??" && location.starts_with("??")) {
                continue;
            }
            known = true;
            const auto name = display_name(function);
            if (stopped || location.starts_with("??") || line_zero(location)) {
                continue; // runtime glue / CRT / libc frames, or past the Crux entry point
            }
            text += "  #" + std::to_string(number++) + ' ' + name + " at " + std::string(location) +
                    std::string(frame.ending.empty() ? std::string_view("\n") : frame.ending);
            entry = entry || name == "main" || name == "main::main";
            located = true;
        }
        stopped = stopped || entry;
        if (!known) {
            continue; // unresolved: the raw line stays
        }
        resolved = true;
        if (!text.empty() && frame.ending.empty()) {
            text.pop_back(); // the log's last line had no line break
        }
        rewritten += text;
        copied = frame.end;
    }
    if (!located) {
        // Names but no file:line anywhere (an unstripped --release ELF: `<fn>` + `??:0:0` per
        // frame): dropping the name-only frames would delete the whole trace. Leave it raw, so
        // the caller warns that there is no debug info (D520, D526).
        resolved = false;
        return std::string(log);
    }
    rewritten.append(log.substr(copied));
    return rewritten;
}

std::string executable_build_id(std::string_view image) {
    const Reader reader{image};
    if (image.starts_with("MZ")) {
        return pe_build_id(reader);
    }
    if (image.starts_with("\x7f"
                          "ELF")) {
        return elf_build_id(reader);
    }
    return {};
}

std::string symbolize_log(const fs::path& executable, const std::string& log,
                          std::string& warning) {
    const auto scan = scan_trace(log);
    if (scan.frames.empty()) {
        return log;
    }
    // D525: a log from another build would name the wrong lines; leave it raw.
    const auto image = read_image(executable);
    if (image.empty()) {
        warning = "cannot read " + executable.string() + "; frames left raw";
        return log;
    }
    const auto id = executable_build_id(image);
    for (const auto& logged : scan.build_ids) {
        if (!id.empty() && !logged.empty() && logged != id) {
            warning = "build id mismatch: the trace is from another build of " +
                      executable.string() + "; frames left raw";
            return log;
        }
    }
    // Test-only (D528): CRUX_INTERNAL_SYMBOLIZER names a fake symbolizer (hanging, chatty,
    // failing) and CRUX_INTERNAL_SYMBOLIZER_TIMEOUT_MS can only lower the wall-time bound, so
    // the timeout and output bounds are testable without a 30 s wait. The override is clamped
    // to >= 1 ms: process() reads 0 as "no timeout", so a 0 override would remove the bound (D529).
    std::string symbolizer = CRUX_LLVM_SYMBOLIZER_PATH;
    if (auto fake = environment_value("CRUX_INTERNAL_SYMBOLIZER")) {
        symbolizer = *fake;
    }
    const auto timeout_ms = static_cast<unsigned>(
        std::max<size_t>(1, internal_lowered_limit("CRUX_INTERNAL_SYMBOLIZER_TIMEOUT_MS",
                                                   symbolize_limits::timeout_ms)));
    if (symbolizer.empty() || symbolizer.ends_with("-NOTFOUND") ||
        !fs::is_regular_file(symbolizer)) {
        warning = "no llvm-symbolizer configured; frames left raw";
        return log;
    }
    // --relativenames: DWARF paths without the compile directory (the remapped source path,
    // as the panic line prints it, D523).
    std::vector<std::string> command{symbolizer, "--obj=" + executable.string(), "--relativenames"};
#ifdef _WIN32
    command.push_back("--relative-address"); // PE frames are RVAs; ELF ones are file vaddrs
#endif
    char buffer[24];
    for (const auto& frame : scan.frames) {
        // A return address points past the call: look up the call instruction itself.
        const auto [end, error] =
            std::to_chars(buffer, buffer + sizeof(buffer), frame.address - 1, 16);
        (void)error;
        command.push_back("0x" + std::string(buffer, end));
    }
    ProcessOutput result{0, {}, {}};
    try {
        result = capture_process(command, symbolize_limits::symbolizer_output, false, timeout_ms);
    } catch (const std::exception& error) {
        warning = std::string(error.what()) + "; frames left raw";
        return log;
    }
    if (result.exit_code != 0) {
        warning = "llvm-symbolizer failed; frames left raw";
        return log;
    }
    if (result.truncated) {
        warning = "llvm-symbolizer output over " +
                  std::to_string(symbolize_limits::symbolizer_output >> 20) +
                  " MiB; frames left raw";
        return log;
    }
    bool resolved = false;
    auto rewritten = rewrite_trace(log, scan, result.out, resolved);
    if (!resolved) {
        // D520: say why nothing changed (a --release build has no debug info by default).
        warning =
            "no debug info in " + executable.string() + "; frames left raw (build with --debug)";
        return log;
    }
    if (scan.over_frames) {
        warning = "over " + std::to_string(symbolize_limits::frames) + " frames; the rest left raw";
    }
    return rewritten;
}
} // namespace crux::project
