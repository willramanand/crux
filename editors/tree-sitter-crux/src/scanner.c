// External scanner: `float_literal` exactly as lex() in src/parser.cpp reads a number.
// A regex token cannot say "a `.` not followed by `.`" (no lookahead), so `1.` / `1._0` (floats
// to the compiler) and `0..10` (integer + range) need this scanner. Anything that is not a float
// returns false and the grammar's `integer_literal` regex takes the number.
#include "tree_sitter/parser.h"

enum TokenType { FLOAT_LITERAL };

void *tree_sitter_crux_external_scanner_create(void) { return 0; }
void tree_sitter_crux_external_scanner_destroy(void *payload) { (void)payload; }
unsigned tree_sitter_crux_external_scanner_serialize(void *payload, char *buffer) {
    (void)payload;
    (void)buffer;
    return 0;
}
void tree_sitter_crux_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
    (void)payload;
    (void)buffer;
    (void)length;
}

static bool is_digit(int32_t c) { return c >= '0' && c <= '9'; }
static bool is_alpha(int32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static bool is_space(int32_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

static void skip_digits(TSLexer *lexer) {
    while (is_digit(lexer->lookahead) || lexer->lookahead == '_') {
        lexer->advance(lexer, false);
    }
}

bool tree_sitter_crux_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
    (void)payload;
    if (!valid_symbols[FLOAT_LITERAL]) {
        return false;
    }
    while (is_space(lexer->lookahead)) {
        lexer->advance(lexer, true);
    }
    if (!is_digit(lexer->lookahead)) {
        return false;
    }
    if (lexer->lookahead == '0') {
        lexer->advance(lexer, false);
        if (lexer->lookahead == 'x' || lexer->lookahead == 'b') {
            return false;  // `0x` / `0b` bodies are integers (the compiler never reads a fraction)
        }
    }
    skip_digits(lexer);
    bool is_float = false;
    if (lexer->lookahead == '.') {
        lexer->mark_end(lexer);
        lexer->advance(lexer, false);
        if (lexer->lookahead == '.') {
            return false;  // `0..=9`: the `.` starts a range operator
        }
        is_float = true;
        skip_digits(lexer);
    }
    if (lexer->lookahead == 'e' || lexer->lookahead == 'E') {
        is_float = true;
        lexer->advance(lexer, false);
        if (lexer->lookahead == '+' || lexer->lookahead == '-') {
            lexer->advance(lexer, false);
        }
        skip_digits(lexer);
    }
    if (!is_float) {
        return false;
    }
    while (is_alpha(lexer->lookahead) || is_digit(lexer->lookahead)) {
        lexer->advance(lexer, false);
    }
    lexer->mark_end(lexer);
    lexer->result_symbol = FLOAT_LITERAL;
    return true;
}
