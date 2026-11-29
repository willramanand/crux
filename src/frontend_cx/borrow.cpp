// P3.5 B0 borrow checker seam (docs/architecture/frontend-crux.md "P3.5 plan"): passes the fns
// the C++ borrow pass checked (crux.hpp BorrowFnRecord, check order) to cxf_borrow, whose
// `crux-borrow-1` dump body src/borrow_dump.cpp writes under --frontend=crux. Shadow mode: the
// C++ borrow checker still decides; B1-B5 widen the facts as the Crux port grows.
#include "crux.hpp"
#include "cxf_abi.h"
#include "frontend_cx/bridge.hpp"
#include "frontend_cx/host.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace crux::frontend_cx {
namespace {
constexpr uint32_t facts_format = 1;

uint32_t narrow(size_t value) {
    return value > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(value);
}

struct Facts {
    std::vector<uint32_t> words;
    std::string bytes;

    // A string: its (start, end) words.
    void text(std::string_view value) {
        words.push_back(narrow(bytes.size()));
        bytes += value;
        words.push_back(narrow(bytes.size()));
    }
};

// Words (compiler/src/borrow/dump.cx `run`): format, unit count, then per unit its module name,
// fn count and each fn's link name, strings as (start, end) byte ranges.
Facts borrow_facts(const Program& program, const std::vector<BorrowFnRecord>& fns) {
    Facts facts;
    facts.words = {facts_format, narrow(program.units.size())};
    size_t next = 0;
    for (size_t i = 0; i < program.units.size(); ++i) {
        facts.text(program.units[i]->module.name);
        const size_t count_at = facts.words.size();
        facts.words.push_back(0);
        uint32_t count = 0;
        for (; next < fns.size() && fns[next].unit == i; ++next) {
            facts.text(fns[next].name);
            ++count;
        }
        facts.words[count_at] = count;
    }
    return facts;
}

CxfBorrowStatus borrow_words(CxfSession* session, const Facts& facts, CxfBorrowed* out,
                             bool null_words = false, bool null_bytes = false) {
    static const uint8_t no_bytes = 0;
    CxfBorrowInput input{};
    input.words = null_words ? nullptr : facts.words.data();
    input.word_count = facts.words.size();
    input.bytes = null_bytes            ? nullptr
                  : facts.bytes.empty() ? &no_bytes
                                        : reinterpret_cast<const uint8_t*>(facts.bytes.data());
    input.byte_len = facts.bytes.size();
    return cxf_borrow(session, &input, out);
}

bool borrow_hook(const Program& program, const std::vector<BorrowFnRecord>& fns, std::string& body,
                 std::string& error) {
    CxfSession* session = thread_session();
    if (!session) {
        error = "has no session";
        return false;
    }
    CxfBorrowed out{};
    if (borrow_words(session, borrow_facts(program, fns), &out) != CxfBorrowStatus_checked ||
        !out.dump) {
        error = "refused the program";
        return false;
    }
    body.assign(reinterpret_cast<const char*>(out.dump), out.dump_len);
    return true;
}
} // namespace

void install_borrow_checker() {
    set_borrow_hook(&borrow_hook);
}

bool borrow_selftest() {
    CxfSession* session = thread_session();
    if (!session) {
        return false;
    }
    // One unit `m` with fns `f` and `g`.
    Facts sample;
    sample.words = {facts_format, 1};
    sample.text("m");
    sample.words.push_back(2);
    sample.text("f");
    sample.text("g");
    CxfBorrowed out{};
    if (borrow_words(session, sample, &out) != CxfBorrowStatus_checked || out.unsupported != 2) {
        return false;
    }
    const std::string_view want =
        "crux-borrow-1\nunits 1\nunit 0 \"m\"\n  fn \"f\" unsupported not-ported\n"
        "  fn \"g\" unsupported not-ported\n";
    if (std::string_view(reinterpret_cast<const char*>(out.dump), out.dump_len) != want) {
        return false;
    }
    // One tampered copy per bound: format, unit count past the words, fn count past the words,
    // a string past the bytes, a reversed range, trailing words.
    auto tampered = [&](size_t word, uint32_t value) {
        Facts copy = sample;
        copy.words[word] = value;
        return borrow_words(session, copy, &out) == CxfBorrowStatus_invalid;
    };
    Facts trailing = sample;
    trailing.words.push_back(0);
    Facts empty;
    empty.words = {facts_format};
    const bool refused =
        tampered(0, 2) && tampered(1, 2) && tampered(4, 3) && tampered(4, 0x7fffffff) &&
        tampered(6, 99) && tampered(5, 3) &&
        borrow_words(session, trailing, &out) == CxfBorrowStatus_invalid &&
        borrow_words(session, empty, &out) == CxfBorrowStatus_invalid &&
        borrow_words(session, sample, &out, true) == CxfBorrowStatus_invalid &&
        borrow_words(session, sample, &out, false, true) == CxfBorrowStatus_invalid &&
        borrow_words(nullptr, sample, &out) == CxfBorrowStatus_invalid &&
        borrow_words(session, sample, nullptr) == CxfBorrowStatus_invalid;
    return refused && borrow_words(session, sample, &out) == CxfBorrowStatus_checked;
}
} // namespace crux::frontend_cx
