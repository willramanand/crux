#include "diagnostic_render.hpp"

#include "diagnostic_index.hpp"
#include "progress.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace crux {
namespace {

std::atomic<bool> g_diag_color{false};
std::atomic<bool> g_diag_rich{false};

size_t decimal_digits(size_t n) {
    size_t digits = 1;
    while (n >= 10) {
        n /= 10;
        ++digits;
    }
    return digits;
}

std::string rjust_number(size_t n, size_t width) {
    auto s = std::to_string(n);
    if (s.size() < width) {
        s.insert(0, width - s.size(), ' ');
    }
    return s;
}

struct LineView {
    std::string expanded;
    // visual_col[byte_col_0_based] = 0-based visual column in `expanded`.
    // Size = raw_line.size() + 1.
    std::vector<size_t> visual_col;
};

std::optional<std::string_view> raw_line_at(std::string_view text, size_t target_line) {
    if (target_line == 0) {
        return std::nullopt;
    }
    size_t line = 1;
    size_t pos = 0;
    while (line < target_line && pos < text.size()) {
        const auto nl = text.find('\n', pos);
        if (nl == std::string_view::npos) {
            return std::nullopt;
        }
        pos = nl + 1;
        ++line;
    }
    if (line != target_line || pos > text.size()) {
        return std::nullopt;
    }
    if (pos == text.size() && !text.empty() && text.back() == '\n') {
        return std::nullopt;
    }
    auto end = text.find('\n', pos);
    if (end == std::string_view::npos) {
        end = text.size();
    }
    if (end > pos && text[end - 1] == '\r') {
        --end;
    }
    return text.substr(pos, end - pos);
}

LineView expand_line_tabs(std::string_view raw) {
    LineView out;
    out.expanded.reserve(raw.size());
    out.visual_col.reserve(raw.size() + 1);
    size_t col = 0;
    for (char c : raw) {
        out.visual_col.push_back(col);
        if (c == '\t') {
            out.expanded.append(4, ' ');
            col += 4;
        } else {
            out.expanded.push_back(c);
            ++col;
        }
    }
    out.visual_col.push_back(col);
    return out;
}

std::optional<std::string_view>
load_source_text(const Source& primary_source, const std::string& file,
                 std::unordered_map<std::string, std::optional<std::string>>& cache) {
    if (file.empty()) {
        return std::nullopt;
    }
    if (file == primary_source.path) {
        return std::string_view(primary_source.text);
    }
    if (const auto found = cache.find(file); found != cache.end()) {
        if (!found->second) {
            return std::nullopt;
        }
        return std::string_view(*found->second);
    }
    if (!primary_source.path.empty() && same_path(fs::path(file), fs::path(primary_source.path))) {
        return std::string_view(primary_source.text);
    }
    auto read = read_bounded(fs::path(file), source_size_limit());
    if (read.status != BoundedRead::Ok) {
        cache.emplace(file, std::nullopt);
        return std::nullopt;
    }
    auto [it, inserted] = cache.emplace(file, std::move(read.text));
    (void)inserted;
    return std::string_view(*it->second);
}

struct VisualSpan {
    size_t start_col = 0; // 0-based visual column
    size_t length = 1;
};

VisualSpan compute_visual_span(const LineView& lv, const Location& loc) {
    const size_t max_byte_col = lv.visual_col.empty() ? 0 : lv.visual_col.size() - 1;
    const size_t raw_start = loc.start.second > 0 ? loc.start.second - 1 : 0;
    const size_t clamped_start = std::min(raw_start, max_byte_col);
    const size_t start_vis = lv.visual_col.empty() ? 0 : lv.visual_col[clamped_start];

    size_t raw_end = raw_start + 1;
    if (loc.end.first == loc.start.first && loc.end.second > loc.start.second) {
        raw_end = loc.end.second - 1;
    } else if (loc.end.first > loc.start.first) {
        raw_end = std::max(raw_start + 1, max_byte_col);
    }
    const size_t clamped_end = std::min(raw_end, max_byte_col);
    const size_t end_vis = lv.visual_col.empty() ? 0 : lv.visual_col[clamped_end];
    const size_t len = end_vis > start_vis ? (end_vis - start_vis) : 1;
    return {start_vis, len};
}

} // namespace

bool valid_color_value(std::string_view value) {
    return value == "auto" || value == "always" || value == "never";
}

bool valid_diagnostic_style(std::string_view value) {
    return value == "auto" || value == "short" || value == "rich";
}

bool stdout_terminal() {
#ifdef _WIN32
    DWORD mode = 0;
    auto* handle = reinterpret_cast<HANDLE>(_get_osfhandle(1)); // NOLINT(performance-no-int-to-ptr)
    return handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &mode) != 0;
#else
    return ::isatty(1) != 0;
#endif
}

bool enable_terminal_vt(bool for_stdout) {
#ifdef _WIN32
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
    auto* handle = GetStdHandle(for_stdout ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD mode = 0;
    if (GetConsoleMode(handle, &mode) == 0) {
        return false;
    }
    if ((mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0) {
        return true;
    }
    return SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
#else
    (void)for_stdout;
    return true;
#endif
}

bool resolve_color(std::string_view flag, bool json, bool for_stdout) {
    if (json) {
        return false;
    }
    if (flag == "always") {
        (void)enable_terminal_vt(for_stdout);
        return true;
    }
    if (flag == "never") {
        return false;
    }
    if (const auto env_color = environment_value("CRUX_COLOR"); env_color && !env_color->empty()) {
        if (*env_color == "always") {
            (void)enable_terminal_vt(for_stdout);
            return true;
        }
        if (*env_color == "never") {
            return false;
        }
    }
    if (const auto no_color = environment_value("NO_COLOR"); no_color && !no_color->empty()) {
        return false;
    }
    if (const auto term = environment_value("TERM"); term && *term == "dumb") {
        return false;
    }
    const bool is_tty = for_stdout ? stdout_terminal() : progress::stderr_terminal();
    if (!is_tty) {
        return false;
    }
    return enable_terminal_vt(for_stdout);
}

bool resolve_rich_style(std::string_view style_flag, std::string_view color_flag, bool json) {
    if (json) {
        return false;
    }
    if (style_flag == "rich") {
        return true;
    }
    if (style_flag == "short") {
        return false;
    }
    if (const auto env_style = environment_value("CRUX_DIAGNOSTIC_STYLE");
        env_style && !env_style->empty()) {
        if (*env_style == "rich") {
            return true;
        }
        if (*env_style == "short") {
            return false;
        }
    }
    const auto env_color = environment_value("CRUX_COLOR");
    return progress::stderr_terminal() || color_flag == "always" ||
           (env_color && *env_color == "always");
}

void set_diagnostic_color(bool enabled) {
    g_diag_color.store(enabled, std::memory_order_relaxed);
}

bool diagnostic_color() {
    return g_diag_color.load(std::memory_order_relaxed);
}

void set_diagnostic_style(bool rich) {
    g_diag_rich.store(rich, std::memory_order_relaxed);
}

bool diagnostic_rich() {
    return g_diag_rich.load(std::memory_order_relaxed);
}

AnsiPalette ansi_palette(bool color) {
    if (!color) {
        return {};
    }
    return {"\x1b[0m",    "\x1b[1m",    "\x1b[1;31m", "\x1b[1;33m",
            "\x1b[1;34m", "\x1b[1;36m", "\x1b[1;32m"};
}

void render_diagnostics_human(const Source& primary_source,
                              const std::vector<std::pair<const Diagnostic*, const char*>>& all,
                              std::ostream& err, bool color, bool rich) {
    const auto p = ansi_palette(color);
    if (!rich) {
        for (const auto& [d, severity] : all) {
            const auto location = d->location.value_or(primary_source.locate(d->span));
            const auto [line, col] = location.start;
            const bool is_err = std::string_view(severity) == "error";
            const auto sev_color = is_err ? p.red_bold : p.yellow_bold;
            err << location.file << ':' << line << ':' << col << ": " << sev_color << severity
                << ' ' << d->code << p.reset << ": " << user_text(d->message) << '\n';
            for (const auto& [related, message] : d->related) {
                err << related.file << ':' << related.start.first << ':' << related.start.second
                    << ": " << p.cyan_bold << "note:" << p.reset << ' ' << user_text(message)
                    << '\n';
            }
        }
        return;
    }

    std::unordered_map<std::string, std::optional<std::string>> file_cache;
    for (const auto& [d, severity] : all) {
        const auto location = d->location.value_or(primary_source.locate(d->span));
        const auto [line, col] = location.start;
        const bool is_err = std::string_view(severity) == "error";
        const auto sev_color = is_err ? p.red_bold : p.yellow_bold;

        err << sev_color << severity << '[' << d->code << ']' << p.reset << p.bold << ": "
            << user_text(d->message) << p.reset << '\n';

        size_t max_line = line;
        for (const auto& [related, rel_msg] : d->related) {
            (void)rel_msg;
            max_line = std::max(max_line, related.start.first);
        }
        const size_t gutter_width = decimal_digits(max_line);
        const std::string pad(gutter_width, ' ');

        if (!location.file.empty()) {
            err << pad << p.blue_bold << "-->" << p.reset << ' ' << location.file << ':' << line
                << ':' << col << '\n';
        }

        const bool has_primary_span =
            d->span.start != 0 || d->span.end != 0 || d->location.has_value();
        if (has_primary_span && line >= 1) {
            if (const auto text = load_source_text(primary_source, location.file, file_cache)) {
                if (const auto raw = raw_line_at(*text, line)) {
                    const auto lv = expand_line_tabs(*raw);
                    const auto vs = compute_visual_span(lv, location);
                    err << pad << ' ' << p.blue_bold << '|' << p.reset << '\n';
                    err << p.blue_bold << rjust_number(line, gutter_width) << " |" << p.reset << ' '
                        << lv.expanded << '\n';
                    err << pad << ' ' << p.blue_bold << '|' << p.reset << ' '
                        << std::string(vs.start_col, ' ') << sev_color
                        << std::string(vs.length, '^') << p.reset << '\n';
                }
            }
        }

        for (const auto& [related, rel_msg] : d->related) {
            const auto rel_line = related.start.first;
            const auto rel_col = related.start.second;
            std::optional<std::string_view> rel_raw;
            if (rel_line >= 1) {
                if (const auto rel_text =
                        load_source_text(primary_source, related.file, file_cache)) {
                    rel_raw = raw_line_at(*rel_text, rel_line);
                }
            }
            if (rel_raw) {
                if (!related.file.empty() && related.file != location.file) {
                    err << pad << p.blue_bold << ":::" << p.reset << ' ' << related.file << ':'
                        << rel_line << ':' << rel_col << '\n';
                }
                const auto lv = expand_line_tabs(*rel_raw);
                const auto vs = compute_visual_span(lv, related);
                err << p.blue_bold << rjust_number(rel_line, gutter_width) << " |" << p.reset << ' '
                    << lv.expanded << '\n';
                err << pad << ' ' << p.blue_bold << '|' << p.reset << ' '
                    << std::string(vs.start_col, ' ') << p.blue_bold << std::string(vs.length, '-')
                    << ' ' << user_text(rel_msg) << p.reset << '\n';
            } else {
                err << pad << ' ' << p.blue_bold << '=' << p.reset << ' ' << p.bold
                    << "note:" << p.reset << ' ';
                if (!related.file.empty()) {
                    err << related.file << ':' << rel_line << ':' << rel_col << ": ";
                }
                err << user_text(rel_msg) << '\n';
            }
        }

        if (d->fix) {
            if (d->fix->empty()) {
                err << pad << ' ' << p.blue_bold << '=' << p.reset << ' ' << p.cyan_bold
                    << "help:" << p.reset << " remove this code\n";
            } else if (d->fix->find('\n') == std::string::npos && d->fix->size() <= 120) {
                err << pad << ' ' << p.blue_bold << '=' << p.reset << ' ' << p.cyan_bold
                    << "help:" << p.reset << " try: " << p.green_bold << *d->fix << p.reset << '\n';
            }
        }

        err << '\n';
    }

    if (!all.empty()) {
        const size_t error_count = primary_source.diagnostics.size();
        const size_t warning_count = primary_source.warnings.size();
        if (error_count > 0) {
            err << p.red_bold << "error" << p.reset << p.bold << ": aborting due to " << error_count
                << " previous " << (error_count == 1 ? "error" : "errors");
            if (warning_count > 0) {
                err << "; " << warning_count << (warning_count == 1 ? " warning" : " warnings")
                    << " emitted";
            }
            err << p.reset << '\n';
            if (explain_diagnostic(primary_source.diagnostics[0].code)) {
                err << p.cyan_bold << "For more information about this error, try `crux explain "
                    << primary_source.diagnostics[0].code << "`." << p.reset << '\n';
            }
        } else if (warning_count > 0) {
            err << p.yellow_bold << "warning" << p.reset << p.bold << ": " << warning_count
                << (warning_count == 1 ? " warning" : " warnings") << " emitted" << p.reset << '\n';
        }
    }
}

namespace {

uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32U - n));
}

} // namespace

std::string sha256_hex(std::string_view data) {
    static constexpr std::array<uint32_t, 64> k = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U,
        0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU,
        0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU,
        0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
        0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
        0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
        0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U,
        0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
        0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U,
        0xc67178f2U};
    std::array<uint32_t, 8> h = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                 0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};

    const uint64_t total_bits = static_cast<uint64_t>(data.size()) * 8U;
    const size_t rem = data.size() % 64;
    const size_t pad_len = (rem < 56 ? 56 - rem : 120 - rem) + 8;
    std::vector<uint8_t> tail(pad_len, 0);
    tail[0] = 0x80U;
    for (size_t i = 0; i < 8; ++i) {
        tail[pad_len - 1 - i] = static_cast<uint8_t>((total_bits >> (i * 8U)) & 0xffU);
    }

    const size_t total_len = data.size() + pad_len;
    const auto byte_at = [&](size_t idx) -> uint8_t {
        return idx < data.size() ? static_cast<uint8_t>(data[idx]) : tail[idx - data.size()];
    };

    for (size_t offset = 0; offset < total_len; offset += 64) {
        std::array<uint32_t, 64> w{};
        for (size_t i = 0; i < 16; ++i) {
            const size_t j = offset + i * 4;
            w[i] = (static_cast<uint32_t>(byte_at(j)) << 24U) |
                   (static_cast<uint32_t>(byte_at(j + 1)) << 16U) |
                   (static_cast<uint32_t>(byte_at(j + 2)) << 8U) |
                   static_cast<uint32_t>(byte_at(j + 3));
        }
        for (size_t i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3U);
            const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10U);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (size_t i = 0; i < 64; ++i) {
            const uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = hh + s1 + ch + k[i] + w[i];
            const uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = s0 + maj;
            hh = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
        h[5] += f;
        h[6] += g;
        h[7] += hh;
    }

    static constexpr char hex_digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint32_t word : h) {
        for (int shift = 28; shift >= 0; shift -= 4) {
            out.push_back(hex_digits[(word >> static_cast<uint32_t>(shift)) & 0xfU]);
        }
    }
    return out;
}

} // namespace crux
