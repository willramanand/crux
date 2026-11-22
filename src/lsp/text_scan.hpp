#pragma once
// A tolerant lexical scan of a document's text (editor-tooling-r3.md R3b.7, D236): bracket
// pairs, text literals, comments and `import` statements, found without a parser so folding,
// selection and signature help keep working on text that does not parse (mid-edit).
#include "bounds.hpp"

#include <cstdint>
#include <span>

namespace crux::lsp {
struct ScanFrame {
    char open = '(';     // '(', '[' or '{'
    uint32_t start = 0;  // offset of the opener
    uint32_t end = 0;    // offset of the closer; `TextScan::unclosed` when it never closed
    int32_t parent = -1; // enclosing frame; -1 = document level
};
// A place where a frame's current segment ends: `;` and `,` (end = the offset, next = after
// it), or the `}` that closes a child block (end = next = after it).
struct ScanCut {
    uint32_t end = 0, next = 0;
    bool comma = false;
};
struct ScanToken {
    enum Kind : char { String = 's', LineComment = 'l', BlockComment = 'b' } kind = String;
    Span span;          // a string includes its quotes; a line comment stops before the newline
    bool closed = true; // false: unterminated string / block comment (runs to the line / text end)
};
struct TextScan {
    static constexpr uint32_t unclosed = UINT32_MAX;
    static constexpr int32_t unseen = -2; // `innermost` for a probe past a truncated scan
    std::vector<ScanFrame> frames;        // in opener order
    std::vector<ScanToken> tokens;        // strings and comments in text order
    std::vector<Span> imports;            // `import ... ;` at document level
    std::vector<int32_t> innermost;       // per probe offset: innermost open frame, -1, or `unseen`
    bool truncated = false;               // the work bound was hit; the rest of the text is unseen
    std::vector<uint32_t> cut_begin;      // CSR over `sorted_cuts`: frame f -> [f + 1, f + 2)
    std::vector<ScanCut> sorted_cuts;
    std::span<const ScanCut> cuts(int32_t frame) const {
        const auto slot = static_cast<size_t>(frame) + 1;
        const auto from = cut_begin[slot];
        const auto to = cut_begin[slot + 1];
        return {sorted_cuts.data() + from, to - from};
    }
    // The string / comment token that holds a cursor placed at `offset` (typing there would
    // extend it), or null.
    const ScanToken* token_at(size_t offset) const;
    // The end of the last code byte before `at`, stepping back over whitespace and comments,
    // never below `floor` (c-debt-batch1: ` from p` placement before a body).
    size_t code_end_before(const std::string& text, size_t at, size_t floor) const;
};
// `probes` ascending. Scanning stops after max_scan_items frames, cuts and tokens (`truncated`).
TextScan scan_text(const std::string& text, const std::vector<size_t>& probes = {});
} // namespace crux::lsp
