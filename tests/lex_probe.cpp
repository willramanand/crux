// S1 slice 1 (crux-fmt-s1.md): dumps the C++ lexer's token stream for one file as
// `<kind> <start> <end>` lines (Token::Kind numbering, End included) so tests/test_fmt_cx.py can
// compare it with the Crux formatter lexer in tools/fmt-cx/. Exit 1 on a lex error.
#include "crux.hpp"

#include <cstdio>
#include <fstream>
#include <iterator>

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
        for (const auto& token : crux::lex(source)) {
            std::printf("%d %zu %zu\n", static_cast<int>(token.kind), token.span.start,
                        token.span.end);
        }
    } catch (const crux::Stop&) {
        std::fprintf(stderr, "lex error\n");
        return 1;
    }
    return 0;
}
