// S1 slices 1-2 (crux-fmt-s1.md): dumps the C++ lexer's piece stream for one file as
// `<kind> <start> <end>` lines (tokens in Token::Kind numbering, End included; trivia as
// 8 + Trivia::Kind, merged in source order) so tests/test_fmt_cx.py can compare it with the
// Crux formatter lexer in tools/fmt-cx/. On a lex error: `error <code> <start> <end>`, exit 1.
#include "crux.hpp"
#include "stack.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string_view>
#include <vector>

namespace {
// Copy of the formatter's `statement_ends` walk (src/formatter.cpp, file-local there): statement
// `match` ends + `@target` annotation ends, the bytes after which the Writer breaks the line.
void statement_ends(const crux::Stmt& statement, std::vector<size_t>& ends);
void expression_ends(const crux::Expr& expression, std::vector<size_t>& ends) {
    for (const auto& argument : expression.args) {
        expression_ends(*argument, ends);
    }
    for (const auto& arm : expression.arms) {
        if (arm->expr) {
            expression_ends(*arm->expr, ends);
        }
        if (arm->body) {
            statement_ends(*arm->body, ends);
        }
    }
}
void statement_ends(const crux::Stmt& statement, std::vector<size_t>& ends) {
    if (statement.kind == crux::Stmt::Match && !statement.if_let_pattern) {
        ends.push_back(statement.expr->span.end);
    }
    for (const auto& child : statement.statements) {
        statement_ends(*child, ends);
    }
    for (const auto* child : {statement.body.get(), statement.otherwise.get(), statement.init.get(),
                              statement.increment.get()}) {
        if (child) {
            statement_ends(*child, ends);
        }
    }
    for (const auto* expression :
         {statement.expr.get(), statement.place.get(), statement.condition.get()}) {
        if (expression) {
            expression_ends(*expression, ends);
        }
    }
}
std::vector<size_t> module_ends(const crux::Module& module) {
    std::vector<size_t> ends;
    for (const auto& function : module.functions) {
        statement_ends(*function.body, ends);
    }
    for (const auto& interface : module.interfaces) {
        for (const auto& requirement : interface.requirements) {
            if (requirement.body) {
                statement_ends(*requirement.body, ends);
            }
        }
    }
    for (const auto& constant : module.constants) {
        expression_ends(*constant.expr, ends);
    }
    auto annotation_ends = [&](const auto& declarations) {
        for (const auto& declaration : declarations) {
            if constexpr (requires { declaration.target_conditions; }) {
                for (const auto& condition : declaration.target_conditions) {
                    ends.push_back(condition.span.end);
                }
            }
            if constexpr (requires { declaration.annotations; }) {
                for (const auto& annotation : declaration.annotations) {
                    ends.push_back(annotation.span.end);
                }
            }
            if constexpr (requires { declaration.user_annotations; }) {
                for (const auto& annotation : declaration.user_annotations) {
                    ends.push_back(annotation.span.end);
                }
            }
        }
    };
    for (const auto& condition : module.target_conditions) {
        ends.push_back(condition.span.end);
    }
    annotation_ends(module.imports);
    annotation_ends(module.functions);
    annotation_ends(module.structures);
    for (const auto& structure : module.structures) {
        annotation_ends(structure.fields);
    }
    annotation_ends(module.enumerations);
    for (const auto& enumeration : module.enumerations) {
        for (const auto& variant : enumeration.variants) {
            for (const auto& annotation : variant.user_annotations) {
                ends.push_back(annotation.span.end);
            }
            for (const auto& field : variant.fields) {
                for (const auto& annotation : field.user_annotations) {
                    ends.push_back(annotation.span.end);
                }
            }
        }
    }
    annotation_ends(module.constants);
    annotation_ends(module.globals);
    annotation_ends(module.aliases);
    annotation_ends(module.interfaces);
    // IS1 C2: conformance statements + `type T.Name` items (list items repeat their struct's).
    for (const auto& conformance : module.conformances) {
        if (conformance.statement) {
            for (const auto& condition : conformance.target_conditions) {
                ends.push_back(condition.span.end);
            }
        }
    }
    annotation_ends(module.associated_definitions);
    annotation_ends(module.static_asserts);
    for (const auto& global : module.globals) {
        if (global.initializer) { // null for `extern C let / var`
            expression_ends(*global.initializer, ends);
        }
    }
    std::sort(ends.begin(), ends.end());
    ends.erase(std::unique(ends.begin(), ends.end()), ends.end());
    return ends;
}
// `--roles` (S1 slice 3): the parser's SyntaxLayout as `r <byte> <role>` lines (roles sorted by
// byte), then `s <byte>` per logical token split (a logical token starting where no lexer token
// does: the rest of a split `>>` / `>=`). A lex or parse error: `error <code> <start> <end>`.
int dump_roles(crux::Source& source) {
    try {
        source.validate();
        const auto tokens = crux::lex(source);
        crux::SyntaxLayout layout;
        const auto module = crux::parse(source, tokens, &layout);
        if (!source.diagnostics.empty()) {
            throw crux::Stop{};
        }
        // `e <byte>` (S1 slice 5): statement ends, sorted, duplicates dropped (impl methods
        // repeat their impl's annotation ends).
        for (const size_t end : module_ends(module)) {
            std::printf("e %zu\n", end);
        }
        for (const auto& [byte, role] : layout.roles) {
            std::printf("r %zu %d\n", byte, static_cast<int>(role));
        }
        size_t lexed = 0;
        for (const auto& token : layout.tokens) {
            while (lexed < tokens.size() && tokens[lexed].span.start < token.span.start) {
                ++lexed;
            }
            if (lexed == tokens.size() || tokens[lexed].span.start != token.span.start) {
                std::printf("s %zu\n", token.span.start);
            }
        }
    } catch (const crux::Stop&) {
        if (source.diagnostics.empty()) {
            std::fprintf(stderr, "parse stopped without a diagnostic\n");
            return 2;
        }
        const auto& error = source.diagnostics.front();
        std::printf("error %d %zu %zu\n",
                    static_cast<int>(std::strtol(error.code.c_str() + 1, nullptr, 10)),
                    error.span.start, error.span.end);
        return 1;
    }
    return 0;
}
} // namespace

// A throw (iostream, allocation) is a clean failure, never an escaped exception
// (clang-tidy bugprone-exception-escape).
int main(int argc, char** argv) try {
    const bool roles = argc == 3 && std::string_view(argv[1]) == "--roles";
    if (argc != 2 && !roles) {
        std::fprintf(stderr, "usage: crux-lex-probe [--roles] <file.cx>\n");
        return 2;
    }
    const char* file = argv[argc - 1];
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "cannot read %s\n", file);
        return 2;
    }
    crux::Source source{file, std::string(std::istreambuf_iterator<char>(in), {}), {}};
    if (roles) {
        return crux::run_on_frontend_stack([&] { return dump_roles(source); });
    }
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
        std::printf("error %d %zu %zu\n",
                    static_cast<int>(std::strtol(error.code.c_str() + 1, nullptr, 10)),
                    error.span.start, error.span.end);
        std::fprintf(stderr, "lex error %s\n", error.code.c_str());
        return 1;
    }
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "crux-lex-probe: %s\n", error.what());
    return 2;
} catch (...) {
    std::fprintf(stderr, "crux-lex-probe: unknown exception\n");
    return 2;
}
