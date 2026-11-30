// P3.1 hybrid hook (frontend-crux.md "C ABI seam"): under --frontend=crux the file lexes run the
// Crux lexer (compiler/src/syntax/lex.cx via cxf_lex) and its SoA columns are rebuilt into the
// std::vector<Token> the C++ parser reads. A lex error becomes the same Source::fail C++ would
// make (code, span, message, related note).
#include "crux.hpp"
#include "cxf_abi.h"
#include "frontend_cx/bridge.hpp"
#include "frontend_cx/host.hpp"
#include "stack.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

namespace crux::frontend_cx {
namespace {
[[noreturn]] void refused(Source& source, CxfLexStatus status) {
    source.fail("E9000",
                "internal compiler error: Crux frontend lexer status " + std::to_string(status) +
                    "; please report",
                {0, 0});
}

std::optional<std::vector<Token>> lex_crux(Source& source, size_t from, size_t to,
                                           const std::vector<Span>* skips) {
    CxfSession* session = thread_session();
    thread_local std::vector<uint32_t> flat;
    flat.clear();
    if (skips) {
        flat.reserve(skips->size() * 2);
        for (const auto& skip : *skips) {
            if (skip.start > UINT32_MAX || skip.end > UINT32_MAX) {
                return std::nullopt; // past any source the lexer accepts: refused like C++
            }
            flat.push_back(static_cast<uint32_t>(skip.start));
            flat.push_back(static_cast<uint32_t>(skip.end));
        }
    }
    static constexpr uint32_t no_skips = 0;
    CxfTokens out{};
    const char* text_data = source.text.data();
    const size_t text_len = source.text.size();
    const auto status = cxf_lex(session, reinterpret_cast<const uint8_t*>(text_data), text_len,
                                from, to, depth_limits().nesting,
                                flat.empty() ? &no_skips : flat.data(), flat.size() / 2, &out);
    if (status == CxfLexStatus_refused && skips) {
        return std::nullopt;
    }
    if (status == CxfLexStatus_failed) {
        if (out.error_code > 9999 || out.error_start > out.error_end || out.error_end > text_len ||
            (out.message_len != 0 && !out.message) || (out.related_len != 0 && !out.related)) {
            refused(source, CxfLexStatus_invalid);
        }
        const Span span{out.error_start, out.error_end};
        std::array<char, 16> code{};
        std::snprintf(code.data(), code.size(), "E%04u", out.error_code);
        std::string msg =
            out.message_len == 0
                ? std::string()
                : std::string(reinterpret_cast<const char*>(out.message), out.message_len);
        Diagnostic diagnostic{code.data(), std::move(msg), span, source.locate(span)};
        if (out.related_len != 0) {
            diagnostic.related.emplace_back(
                source.locate(span),
                std::string(reinterpret_cast<const char*>(out.related), out.related_len));
        }
        source.fail(std::move(diagnostic));
    }
    if (status != CxfLexStatus_lexed) {
        refused(source, status);
    }
    if (out.count == 0 || !out.starts || !out.ends || !out.kinds) {
        refused(source, CxfLexStatus_invalid);
    }
    std::vector<Token> tokens;
    tokens.reserve(out.count);
    for (uint32_t k = 0; k < out.count; ++k) {
        const uint32_t start = out.starts[k], end = out.ends[k];
        const uint8_t kind = out.kinds[k];
        if (start > end || end > text_len || kind > 7 ||
            (kind == Token::End) != (k + 1 == out.count)) {
            refused(source, CxfLexStatus_invalid);
        }
        if (kind == 7) {
            tokens.emplace_back(std::string(lazy_body_text), Span{start, end}, Token::Symbol);
        } else if (kind == Token::End) {
            tokens.emplace_back(std::string("<eof>", 5), Span{start, end}, Token::End);
        } else {
            std::string tok_text =
                start == end ? std::string() : std::string(text_data + start, end - start);
            tokens.emplace_back(std::move(tok_text), Span{start, end},
                                static_cast<Token::Kind>(kind));
        }
    }
    return tokens;
}
} // namespace

void install_lexer() {
    set_lex_hook(&lex_crux);
}
} // namespace crux::frontend_cx
