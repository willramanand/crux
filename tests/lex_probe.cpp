// S1 slices 1-2 (crux-fmt-s1.md): dumps the C++ lexer's piece stream for one file as
// `<kind> <start> <end>` lines (tokens in Token::Kind numbering, End included; trivia as
// 8 + Trivia::Kind, merged in source order) so tests/test_fmt_cx.py can compare it with the
// Crux formatter lexer in tools/fmt-cx/. On a lex error: `error <code> <start> <end>`, exit 1.
#include "crux.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <vector>

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: crux-lex-probe <file.cx>\n");
        return 2;
    }
    std::ifstream in(argv[1], std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "cannot read %s\n", argv[1]);
        return 2;
    }
    crux::Source source{argv[1], std::string(std::istreambuf_iterator<char>(in), {}), {}};
    try {
        source.validate();
        // Tokens and trivia merged in source order; trivia kind = 8 + Trivia::Kind.
        std::vector<crux::Trivia> trivia;
        const auto tokens = crux::lex(source, &trivia);
        size_t next_trivia = 0;
        for (const auto& token : tokens) {
            while (next_trivia < trivia.size() &&
                   trivia[next_trivia].span.start < token.span.start + 1) {
                const auto& piece = trivia[next_trivia++];
                std::printf("%d %zu %zu\n", 8 + static_cast<int>(piece.kind), piece.span.start,
                            piece.span.end);
            }
            std::printf("%d %zu %zu\n", static_cast<int>(token.kind), token.span.start,
                        token.span.end);
        }
    } catch (const crux::Stop&) {
        // `error <code number> <start> <end>`: the first diagnostic (E0007 -> 7) and its span.
        if (source.diagnostics.empty()) {
            std::fprintf(stderr, "lex stopped without a diagnostic\n");
            return 2;
        }
        const auto& error = source.diagnostics.front();
        std::printf("error %d %zu %zu\n", std::atoi(error.code.c_str() + 1), error.span.start,
                    error.span.end);
        std::fprintf(stderr, "lex error %s\n", error.code.c_str());
        return 1;
    }
    return 0;
}
