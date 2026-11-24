// Hover on builtin types and keywords (c-lsp-interp, R3 best-editor bar): one table of short docs
// (size / align / range, one line each) with the manual section that explains them. Sizes are the
// 64-bit layouts every target uses today (manual ch. 3 "Scalar types").
#include "../memory_ops.hpp"
#include "server.hpp"
#include "text_scan.hpp"

#include <algorithm>

namespace crux::lsp {
namespace {
struct BuiltinDoc {
    std::string_view name, code, doc, chapter;
};
constexpr std::string_view scalars = "03-types.md#scalar-types";
constexpr std::string_view unsafe_chapter = "14-unsafe-raw-memory.md#unsafe-blocks-and-functions";
constexpr std::array<BuiltinDoc, 21> builtin_docs = {{
    {"i8", "i8", "Signed 8-bit integer: 1 byte, align 1; -128 to 127.", scalars},
    {"i16", "i16", "Signed 16-bit integer: 2 bytes, align 2; -32768 to 32767.", scalars},
    {"i32", "i32", "Signed 32-bit integer: 4 bytes, align 4; -2147483648 to 2147483647.", scalars},
    {"i64", "i64",
     "Signed 64-bit integer: 8 bytes, align 8; -9223372036854775808 to 9223372036854775807.",
     scalars},
    {"i128", "i128", "Signed 128-bit integer: 16 bytes, align 16; -2^127 to 2^127 - 1.", scalars},
    {"u8", "u8", "Unsigned 8-bit integer: 1 byte, align 1; 0 to 255.", scalars},
    {"u16", "u16", "Unsigned 16-bit integer: 2 bytes, align 2; 0 to 65535.", scalars},
    {"u32", "u32", "Unsigned 32-bit integer: 4 bytes, align 4; 0 to 4294967295.", scalars},
    {"u64", "u64", "Unsigned 64-bit integer: 8 bytes, align 8; 0 to 18446744073709551615.",
     scalars},
    {"u128", "u128", "Unsigned 128-bit integer: 16 bytes, align 16; 0 to 2^128 - 1.", scalars},
    {"isize", "isize",
     "Signed pointer-width integer: 8 bytes, align 8 (64-bit on every target today); range of "
     "`i64`.",
     scalars},
    {"usize", "usize",
     "Unsigned pointer-width integer: 8 bytes, align 8 (64-bit on every target today); range of "
     "`u64`. Sizes, lengths and indexes.",
     scalars},
    {"f32", "f32", "IEEE 754 binary32 float: 4 bytes, align 4; about 7 decimal digits.",
     "03-types.md#floating-point"},
    {"f64", "f64", "IEEE 754 binary64 float: 8 bytes, align 8; about 15-17 decimal digits.",
     "03-types.md#floating-point"},
    {"bool", "bool", "`true` / `false`: 1 byte, align 1; not an integer.",
     "03-types.md#bool-and-comparisons"},
    {"char", "char",
     "One Unicode scalar value: 4 bytes, align 4; U+0000 to U+D7FF and U+E000 to U+10FFFF.",
     "03-types.md#char"},
    {"void", "void", "No result: size 0; only as a return type.", scalars},
    {"never", "never",
     "The result type of a function that does not return: no value, a call ends the path.",
     "01-tour.md#control-flow"},
    {"unsafe", "unsafe",
     "Keyword: an `unsafe { }` block vouches for its raw-pointer operations; an `unsafe fn` is "
     "called only inside one.",
     unsafe_chapter},
    {"raw", "&raw place / &raw mut place",
     "Keyword after `&`: the place's address as a raw pointer (`const T*` / `T*`); making it is "
     "safe, using it needs `unsafe`.",
     unsafe_chapter},
    // H2.3b (D672-D677): the inferred `Plain` bound; hovered only in a bound slot.
    {"Plain", "T: Plain",
     "Bound: every bit pattern of `T` is a valid value, so `bitcast`, `bytes_of`, `zeroed` and "
     "`read_from` are safe. Inferred, never implemented (`impl Plain` is E0832): integers, "
     "floats, sized arrays of Plain, and structs of Plain fields with no padding bytes and no "
     "destructor. Not Plain: `bool`, `char`, enums, pointers, references, owners, optionals, "
     "views, `Uninit<T>`. An instance that is not Plain is E0832; a `T: Plain` value is "
     "copyable.",
     "14-unsafe-raw-memory.md#plain-types-and-byte-operations"},
}};
constexpr std::string_view plain_chapter =
    "14-unsafe-raw-memory.md#plain-types-and-byte-operations";
// H2.3b (spec section 15 Raw memory rules 3 / 4 / 7): `std::memory` byte operations.
constexpr std::array<BuiltinDoc, 6> byte_operation_docs = {{
    {"bitcast", "memory::bitcast<U>(v: T): U",
     "Rereads `v`'s bytes as `U`. Safe: both types Plain (E0832) and the same size (E0831).",
     plain_chapter},
    {"transmute", "memory::transmute<U>(v: T): U",
     "Rereads `v`'s bytes as `U` for any equal-sized types (E0831); needs `unsafe { }` (E0830): "
     "the bytes must be a valid `U`. Prefer `bitcast` for Plain types.",
     plain_chapter},
    {"bytes_of", "memory::bytes_of(v: &T): Slice<u8>",
     "Views a Plain `v` (E0832) as its bytes; the view borrows `v`.", plain_chapter},
    {"bytes_of_mut", "memory::bytes_of_mut(v: &mut T): SliceMut<u8>",
     "Views a Plain `v` (E0832) as mutable bytes; the view borrows `v` mutably.", plain_chapter},
    {"zeroed", "memory::zeroed<T>(): T", "An all-zero `T`; `T` must be Plain (E0832).",
     plain_chapter},
    {"read_from", "memory::read_from<T>(bytes: Slice<u8>, offset: usize): T",
     "Copies a Plain `T` (E0832) out of `bytes` at any `offset` (unaligned is fine); "
     "bounds-checked, past the end panics P0006.",
     plain_chapter},
}};
const BuiltinDoc* byte_operation_doc(std::string_view name) {
    for (const auto& doc : byte_operation_docs) {
        if (doc.name == name) {
            return &doc;
        }
    }
    return nullptr;
}
// `Plain` at `index` sits in a generic bound slot: `<T: A + Plain>` / `<U, T: Plain>` (the
// bound list back to a `:` after a parameter name whose enclosing bracket is `<`).
bool plain_bound_slot(const std::vector<Token>& tokens, size_t index) {
    int depth = 0;
    size_t colon = 0;
    bool found = false;
    for (size_t i = index; i-- > 0;) {
        const auto& text = tokens[i].text;
        if (text == ">" || text == ">>") {
            depth += text == ">" ? 1 : 2;
        } else if (text == "<") {
            if (depth == 0) {
                return false;
            }
            --depth;
        } else if (depth == 0 && text == ":") {
            colon = i;
            found = true;
            break;
        } else if (depth == 0 &&
                   (text == "," || text == "(" || text == ")" || text == "{" || text == "}" ||
                    text == ";" || text == "[" || text == "]" || text == "=")) {
            return false;
        }
    }
    if (!found || colon < 2 || tokens[colon - 1].kind != Token::Word) {
        return false;
    }
    depth = 0;
    for (size_t i = colon - 1; i-- > 0;) {
        const auto& text = tokens[i].text;
        if (text == ">" || text == ")" || text == "]" || text == "}") {
            ++depth;
        } else if (text == ">>") {
            depth += 2;
        } else if (text == "<" || text == "(" || text == "[" || text == "{") {
            if (depth == 0) {
                return text == "<";
            }
            --depth;
        } else if (depth == 0 && text == ";") {
            return false;
        }
    }
    return false;
}
const BuiltinDoc* builtin_doc(std::string_view name) {
    for (const auto& doc : builtin_docs) {
        if (doc.name == name) {
            return &doc;
        }
    }
    return nullptr;
}
} // namespace
std::optional<std::pair<Span, std::string>> Server::builtin_site(Analysis& analysis,
                                                                 size_t offset) {
    const auto& tokens = analysis.layout.tokens;
    const auto at = std::partition_point(
        tokens.begin(), tokens.end(), [&](const Token& token) { return token.span.end <= offset; });
    if (at == tokens.end() || at->span.start > offset) {
        return std::nullopt;
    }
    const auto previous = [&](const auto& from) -> const Token* {
        return from == tokens.begin() ? nullptr : &*(from - 1);
    };
    const auto manual = [&](std::string_view chapter) {
        const auto directory = manual_uri(analysis.source->path);
        return directory.empty()
                   ? std::string()
                   : "\n\nManual: [" + std::string(chapter.substr(0, chapter.find('#'))) + "](" +
                         directory + std::string(chapter) + ")";
    };
    const auto answer = [&](const std::string& code, std::string_view doc,
                            std::string_view chapter) {
        return std::make_pair(at->span, "```crux\n" + code + "\n```\n\n" + std::string(doc) +
                                            manual(chapter));
    };
    if (at->kind == Token::Symbol && at->text == "*") {
        // `T*` / `const T*` in a type slot: the star right after a type the checker resolved
        // (or after another such star, `T**`). A dereference `*p` follows no type path.
        size_t stars = 1;
        auto before = at;
        while (before != tokens.begin() && (before - 1)->kind == Token::Symbol &&
               (before - 1)->text == "*" && (before - 1)->span.end == before->span.start) {
            --before, ++stars;
        }
        const auto* type = previous(before);
        if (!type) {
            return std::nullopt;
        }
        const auto path =
            std::find_if(analysis.layout.type_paths.begin(), analysis.layout.type_paths.end(),
                         [&](const Span& span) { return span.end == type->span.end; });
        if (path == analysis.layout.type_paths.end() || path->end > analysis.source->text.size()) {
            return std::nullopt;
        }
        const auto* qualifier =
            previous(std::partition_point(tokens.begin(), tokens.end(), [&](const Token& token) {
                return token.span.start < path->start;
            }));
        const bool read_only =
            qualifier && qualifier->kind == Token::Word && qualifier->text == "const";
        const auto pointee = analysis.source->text.substr(path->start, path->end - path->start) +
                             std::string(stars - 1, '*');
        // `T*?`: the `?` right after this star makes the pointer optional (may be `none`).
        const auto after = at + 1;
        const bool optional = after != tokens.end() && after->kind == Token::Symbol &&
                              after->text == "?" && after->span.start == at->span.end;
        const auto code = (read_only ? "const " : "") + pointee + "*" + (optional ? "?" : "");
        return answer(code,
                      std::string(optional ? "Optional raw pointer to `" : "Raw pointer to `") +
                          (read_only ? "const " : "") + pointee +
                          (optional ? "`: 8 bytes, align 8; null is `none`, unwrap it before use. "
                                      "Reading or writing through it needs `unsafe`"
                                    : "`: 8 bytes, align 8; never null (`T*?` may be). Reading or "
                                      "writing through it needs `unsafe`") +
                          (read_only ? "; the pointee is read-only." : "."),
                      unsafe_chapter);
    }
    if (at->kind == Token::Text && at->text.starts_with('$')) {
        // A builtin type inside a `$"` hole (`{x as i32}`): the layout token is the whole
        // literal, so descend through the holes (nested `$"` too) to the hole word.
        Source scan;
        scan.text = analysis.source->text;
        size_t start = at->span.start;
        try {
            for (;;) {
                const auto holes = interpolation_holes(scan, start);
                const auto hole = std::find_if(holes.begin(), holes.end(), [&](const auto& h) {
                    return h.open < offset && offset < h.close;
                });
                if (hole == holes.end()) {
                    return std::nullopt;
                }
                const auto inner = lex_interpolation_hole(scan, hole->open + 1, hole->split);
                const auto part = std::find_if(inner.begin(), inner.end(), [&](const Token& t) {
                    return t.kind != Token::End && t.span.start <= offset && offset < t.span.end;
                });
                if (part == inner.end()) {
                    return std::nullopt;
                }
                if (part->kind == Token::Text && scan.text.compare(part->span.start, 1, "$") == 0) {
                    start = part->span.start;
                    continue;
                }
                const auto* doc = part->kind == Token::Word ? builtin_doc(part->text) : nullptr;
                if (!doc || doc->name == "raw" || doc->name == "Plain") {
                    return std::nullopt;
                }
                return std::make_pair(part->span, "```crux\n" + std::string(doc->code) +
                                                      "\n```\n\n" + std::string(doc->doc) +
                                                      manual(doc->chapter));
            }
        } catch (...) {
            return std::nullopt;
        }
    }
    if (at->kind != Token::Word) {
        return std::nullopt;
    }
    // H2.3b byte operations, only as `memory::name` where `memory` names the imported std.memory
    // (c-static-assert-ed4; a user module bound as `memory` keeps its own hover, c-raw-mem-ed).
    if (const auto* colons = previous(at);
        colons && colons->text == "::" && colons != &tokens.front()) {
        const auto* module = colons - 1;
        const auto bound = analysis.import_aliases.find(module->text);
        const bool bare = module == &tokens.front() || (module - 1)->text != "::";
        // The full path `std::memory::name` (legal once std::memory is imported, any alias).
        const bool full =
            !bare && module->text == "memory" && module - 1 != &tokens.front() &&
            (module - 2)->kind == Token::Word && (module - 2)->text == "std" &&
            (module - 2 == &tokens.front() || (module - 3)->text != "::") &&
            std::any_of(analysis.import_aliases.begin(), analysis.import_aliases.end(),
                        [](const auto& alias) { return crux::is_memory_module(alias.second); });
        const bool std_memory =
            module->kind == Token::Word && ((bare && bound != analysis.import_aliases.end() &&
                                             crux::is_memory_module(bound->second)) ||
                                            full);
        if (const auto* op = byte_operation_doc(at->text); op && std_memory) {
            return answer(std::string(op->code), op->doc, op->chapter);
        }
    }
    // c-unsafe-ed (H2.5, D687): the builtin `StringView.from_utf8_unchecked` (any alias of
    // StringView before the `.`; a user method of that name resolves first, never here). The
    // receiver mirrors the checker's retype_primitive (c-debt-batch1): one bare word that is
    // an import alias of `std.string.StringView` (the root unit's builtin_types), or the bare
    // `StringView` inside the shipped std. As a `.from_utf8_unchecked` receiver, a `::` path
    // (`std::string::StringView.from_utf8_unchecked`) is E0110 in the checker, so it gets no
    // contract hover; nor does a member receiver (`x.StringView.from_utf8_unchecked(..)`,
    // c-debt-batch2). In a type slot the full path is legal (full_path below).
    const auto names_string_view = [&](const Token* receiver) {
        if (receiver->kind != Token::Word ||
            (receiver != &tokens.front() &&
             ((receiver - 1)->text == "::" || (receiver - 1)->text == "."))) {
            return false;
        }
        const Unit* root = analysis.program && !analysis.program->units.empty()
                               ? analysis.program->units.front().get()
                               : nullptr;
        if (root) {
            if (const auto found = root->builtin_types.find(receiver->text);
                found != root->builtin_types.end()) {
                return found->second == Type::string_view_name;
            }
            return root->shipped_std && receiver->text == "StringView";
        }
        const auto bound = analysis.import_aliases.find(receiver->text);
        return bound != analysis.import_aliases.end() && bound->second == Type::string_view_path;
    };
    // c-debt-batch9 (R2.C row): the type name itself, under the same receiver rule (an import
    // alias of std.string.StringView, or bare inside the shipped std); a user item resolves first.
    // c-debt-batch10: not the alias name an import declares (`import .. as Text;`): it spells
    // no type at that site. A `StringView:` field label resolves to the field first.
    const auto declares_name = [&] {
        const Token* before = previous(at);
        if (!before || before->text != "as") {
            return false;
        }
        for (auto walk = at - 1; walk != tokens.begin();) {
            --walk;
            // c-debt-batch11: a `{` right after `::` / `.` opens an import name list (no such
            // syntax today, E0003; kept so a recovered file reads the same), so walk on.
            const bool list_open = walk->text == "{" && walk != tokens.begin() &&
                                   ((walk - 1)->text == "::" || (walk - 1)->text == ".");
            if (walk->text == ";" || walk->text == "}" || (walk->text == "{" && !list_open)) {
                return false;
            }
            if (walk->kind == Token::Word && walk->text == "import") {
                return true;
            }
        }
        return false;
    };
    // c-debt-batch10: also the last segment of the spelled path `std::string::StringView`
    // (an import path or a qualified type); `x::StringView` of another module is not it.
    // c-debt-batch11: like the `std::memory::name` rule, only once the file imports from
    // std.string (or inside the shipped std); without it the path is unresolved.
    const auto string_imported = [&] {
        const Unit* root = analysis.program && !analysis.program->units.empty()
                               ? analysis.program->units.front().get()
                               : nullptr;
        if (root && root->shipped_std) {
            return true;
        }
        return std::any_of(
            analysis.import_aliases.begin(), analysis.import_aliases.end(), [](const auto& alias) {
                // D780: the hidden `$text` import of the leaf std.string.view is no import.
                return !alias.first.starts_with('$') &&
                       (alias.second == "std.string" || alias.second.rfind("std.string.", 0) == 0);
            });
    };
    const auto full_path = [&] {
        if (at->text != "StringView" || at - tokens.begin() < 4 || !string_imported()) {
            return false;
        }
        const auto* path = &*(at - 4);
        return path[0].text == "std" && path[1].text == "::" && path[2].text == "string" &&
               path[3].text == "::" &&
               (path == &tokens.front() || ((path - 1)->text != "::" && (path - 1)->text != "."));
    };
    if ((names_string_view(&*at) && !declares_name()) || full_path()) {
        return answer(at->text == "StringView"
                          ? std::string("std::string::StringView")
                          : "type " + std::string(at->text) + " = std::string::StringView",
                      "Read-only view of UTF-8 bytes (a text literal's type): pointer + length, "
                      "16 bytes, align 8, Copy, no allocation. `.byte_len()` counts bytes, "
                      "`.bytes()` is a `Slice<u8>`.",
                      "03-types.md#text-literals-and-stringview");
    }
    if (const auto* dot = previous(at); at->text == "from_utf8_unchecked" && dot &&
                                        dot->text == "." && dot != &tokens.front() &&
                                        names_string_view(dot - 1)) {
        return answer("unsafe fn StringView.from_utf8_unchecked(bytes: Slice<u8>): StringView",
                      "Views `bytes` as text without checking it. Contract: `bytes` is "
                      "well-formed UTF-8. Needs `unsafe { }` (E0830); binding or returning the "
                      "result is E0902 until views carry loans. `utf8::view` checks instead.",
                      "14-unsafe-raw-memory.md#views-from-raw-parts");
    }
    if (at->text == "unsafe") {
        // c-unsafe-ed: the block vs the fn form; a block says whether its `// SAFETY:` comment
        // (manual ch. 14 convention) sits on the comment lines right above it.
        const auto next = at + 1;
        if (next != tokens.end() && next->kind == Token::Word && next->text == "fn") {
            return answer("unsafe fn",
                          "Declares a contract the compiler cannot check: every call sits inside "
                          "an `unsafe { }` block (else E0830), where the caller vouches for it. "
                          "State the contract in the doc comment.",
                          unsafe_chapter);
        }
        if (next != tokens.end() && next->text == "{") {
            const auto& text = analysis.source->text;
            size_t line = text.rfind('\n', at->span.start == 0 ? 0 : at->span.start - 1);
            line = line == std::string::npos ? 0 : line + 1;
            // D-C109: the comments above the line holding the block, also when the block is an
            // expression (`let v = unsafe {`); a `/* .. */` comment ending the line above counts.
            // c-debt-batch5: comments come from the lexer-order scan (text_scan.hpp), so a `/*`
            // inside a block comment, a line comment or a text (`see src/*.c */`) opens nothing.
            // c-debt-batch5 nit: only the text before the block's line is scanned (bounded work
            // per hover); a truncated scan has not seen the comments above -> no SAFETY claim.
            // c-fmt-newline nit: the scan runs up to the block itself, so a block comment
            // closing on the block's own line (`/* SAFETY: ..\n */ unsafe {`) is seen closed and
            // judged like a comment on the line above (it must start its first line).
            const auto scan = scan_text(text.substr(0, at->span.start));
            bool safety = false;
            if (!scan.truncated && !scan.tokens.empty()) {
                const auto& comment = scan.tokens.back();
                if (comment.kind == ScanToken::BlockComment && comment.closed &&
                    comment.span.end > line &&
                    text.find_first_not_of(" \t", comment.span.end) == at->span.start) {
                    size_t from =
                        comment.span.start == 0 ? 0 : text.rfind('\n', comment.span.start - 1);
                    from = from == std::string::npos ? 0 : from + 1;
                    if (text.find_first_not_of(" \t", from) == comment.span.start) {
                        safety =
                            text.substr(comment.span.start, comment.span.end - comment.span.start)
                                .find("SAFETY:") != std::string::npos;
                        line = from;
                    } else {
                        line = 0; // code before the comment: no comment lines above count
                    }
                }
            }
            while (!scan.truncated && !safety && line > 0) {
                // The last byte before the '\n' ending the line above, past trailing blanks.
                auto last = line - 1;
                while (last > 0 && (text[last - 1] == ' ' || text[last - 1] == '\t' ||
                                    text[last - 1] == '\r')) {
                    --last;
                }
                const auto after = std::partition_point(
                    scan.tokens.begin(), scan.tokens.end(),
                    [&](const ScanToken& token) { return token.span.start < last; });
                if (last == 0 || after == scan.tokens.begin()) {
                    break;
                }
                const auto& comment = *(after - 1);
                if (comment.kind == ScanToken::String || !comment.closed ||
                    comment.span.end < last || comment.span.end > line - 1) {
                    break; // the line above ends in code, a text or a blank line
                }
                size_t from =
                    comment.span.start == 0 ? 0 : text.rfind('\n', comment.span.start - 1);
                from = from == std::string::npos ? 0 : from + 1;
                if (text.find_first_not_of(" \t", from) != comment.span.start) {
                    break; // code before the comment on its first line
                }
                // D-C103: doc comments (`///`, `//!`) never count as the SAFETY comment; `////`
                // is a plain comment (docs.cpp rule), so it still can be one.
                const auto first = comment.span.start;
                const bool doc_line = comment.kind == ScanToken::LineComment &&
                                      first + 2 < comment.span.end &&
                                      (text[first + 2] == '!' ||
                                       (text[first + 2] == '/' &&
                                        (first + 3 >= comment.span.end || text[first + 3] != '/')));
                if (doc_line) {
                    break;
                }
                safety = text.substr(first, comment.span.end - first).find("SAFETY:") !=
                         std::string::npos;
                line = from;
            }
            return answer("unsafe { }",
                          std::string("Block: the caller vouches for the contracts of the unsafe "
                                      "operations inside (unsafe calls, `*p`, pointer methods, "
                                      "`transmute`, `assume_init`, raw views); otherwise an "
                                      "ordinary block. ") +
                              (scan.truncated ? ""
                               : safety       ? "Its `// SAFETY:` comment says why they hold."
                                              : "No `// SAFETY:` comment above it: by "
                                                "convention one says why the contracts hold."),
                          unsafe_chapter);
        }
    }
    const auto* doc = builtin_doc(at->text);
    if (!doc) {
        return std::nullopt;
    }
    if (doc->name == "Plain") {
        // A bound slot only: `<T: Plain>`, `<T: Copy + Plain>`: walk back over the `+` list to
        // the `:` after a type parameter whose enclosing bracket is `<` (a field / parameter
        // `x: Plain` sits in `{` / `(`). A user item named `Plain` resolves first.
        if (!plain_bound_slot(tokens, static_cast<size_t>(at - tokens.begin()))) {
            return std::nullopt;
        }
    }
    if (doc->name == "raw") {
        // Contextual (D595): `&raw` followed by an operand (`&raw x`, `&raw mut x`, `&raw *p`);
        // `&raw as T` / `&raw else` / `&raw;` / `&raw.f` / `&raw(x)` borrow a name `raw`.
        const auto* amp = previous(at);
        const auto next = at + 1;
        if (!amp || amp->text != "&" || next == tokens.end() || next->kind == Token::End ||
            (next->kind == Token::Symbol && next->text != "*") ||
            (next->kind == Token::Word && (next->text == "as" || next->text == "else"))) {
            return std::nullopt;
        }
    }
    return answer(std::string(doc->code), doc->doc, doc->chapter);
}
} // namespace crux::lsp
