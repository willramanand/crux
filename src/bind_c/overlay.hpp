// `crux bind-c --overlay` (H9.3a, native-interop.md "Binding overlays", D-C74): a hand-written or
// generated (scripts/vk_overlay.py from vk.xml) TOML file of pointer contracts per function
// parameter, plus the COM binding config (H9.3b / H9.3c: Share / Transfer per interface with an
// SDK citation, `status` methods). Untrusted input: size, counts and strings are bounded, names
// must be ASCII C identifiers, unknown keys and contract kinds are refused.
#pragma once

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace crux::bind_c {
constexpr size_t overlay_max_bytes = size_t{8} * 1024 * 1024;
constexpr size_t overlay_max_entries = size_t{1} << 18;
constexpr size_t overlay_max_string = 1024;

// One proved (or stated) contract. `kind`: "nonnull", "optional", "reads" (`_In_reads_(n)`, vk
// `len` on a const pointer), "writes" (`_Out_writes_(n)`), "cstring" (vk `null-terminated`),
// "com_outptr", "com_outptr_opt", "unknown". `len` = the sibling parameter, a member path `a->b`
// or a decimal constant (reads / writes only).
struct Contract {
    std::string kind;
    std::string len;
    bool operator==(const Contract&) const = default;
};

struct ComInterfaceConfig {
    std::string share;    // SDK citation; empty = not Share
    std::string transfer; // SDK citation; empty = not Transfer
};

// Implicit move: std::map / std::set move allocates on MSVC (bad_alloc only; as Program, crux.hpp).
// NOLINTNEXTLINE(bugprone-exception-escape): no sane alternative, the members are the layout
struct Overlay {
    // function -> parameter -> contract.
    std::map<std::string, std::map<std::string, Contract>> params;
    // function -> "nullable" / "nonnull" result.
    std::map<std::string, std::string> results;
    std::map<std::string, ComInterfaceConfig> interfaces;
    // "Interface.Method" whose positive HRESULT success codes are returned (D-C72).
    std::set<std::string> status;
    // "Interface.Method" whose wrapper stays `unsafe fn` although its arguments are proved
    // (D-C355: a contract beyond argument validity).
    std::set<std::string> unsafe_methods;
    // "Interface.Method.param": a pointer proved one element although a count-like integer
    // parameter sits beside it (D-C359).
    std::set<std::string> single_params;
    // C type names (typedef or record tag) whose integer value is an address (D-C360): never
    // part of a proved COM wrapper parameter.
    std::set<std::string> address_types;
    // "Interface.Method" or "Interface.*" -> the SDK citation that the callee AddRefs every
    // interface pointer it keeps (D-C363): only these wrappers may borrow an interface argument
    // in safe code (retention is not visible in a header).
    std::map<std::string, std::string> addref;
};

// Whether `kind` is a contract kind an overlay may state.
bool contract_kind(std::string_view kind);
// nullopt with `error` naming the first problem (never echoes file bytes).
std::optional<Overlay> read_overlay(const std::filesystem::path& path, std::string& error);
std::optional<Overlay> parse_overlay(std::string_view text, std::string& error);
} // namespace crux::bind_c
