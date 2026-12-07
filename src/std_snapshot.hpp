#pragma once

// Phase 8A: MAC-verified binary pre-compiled stdlib snapshot (`std.cxmod`) in `CLYNX_STD_CACHE`.
//
// Stores a self-contained, position-independent binary bundle of checked & borrow-checked
// `shipped_std` units (source text + target-selected, checked `Module` AST + borrow results +
// `Program`-level nominal/conformance/layout/body-check tables) under
// `<std_cache>/snapshot/<ctx_key>.cxmod`.
//
// Security & soundness invariants:
//   - Magic `"CXMD01\0\0"`, version `1`, keyed BLAKE3 MAC verified in constant time over the
//     entire header + payload BEFORE parsing any payload byte.
//   - Hard file size cap (`std_snapshot_max_bytes = 64 MiB`), unit cap (`4096`), string cap,
//     AST recursion depth cap (`512`), and EVERY count bounded against remaining bytes BEFORE
//     any `.reserve(...)`.
//   - Every hydrated `shipped_std` file is freshness-verified against disk (`FileStatMeta` outside
//     the 2s racily-clean window, or full BLAKE3 byte comparison inside the 2s window). Any edit,
//     corruption, truncation, oversize file, symlink, or pointer/bounds mismatch falls back
//     silently to normal `.cx` loading and self-heals on publish.

#include "build_cache.hpp"
#include "crux.hpp"
#include "hash.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux {

inline constexpr char std_snapshot_magic[8] = {'C', 'X', 'M', 'D', '0', '1', '\0', '\0'};
inline constexpr uint32_t std_snapshot_version = 1;
inline constexpr size_t std_snapshot_header_bytes = 48; // 8 magic + 4 ver + 4 flags + 32 MAC
inline constexpr size_t std_snapshot_max_bytes = size_t{64} << 20; // 64 MiB
inline constexpr size_t std_snapshot_max_units = 4096;
inline constexpr size_t std_snapshot_max_strings = size_t{1} << 22;
inline constexpr size_t std_snapshot_max_depth = 512;

// Returns false when `CLYNX_STD_SNAPSHOT` (fallback `CRUX_STD_SNAPSHOT`) is `"off"`, `"0"`,
// or `"false"`; true otherwise.
bool std_snapshot_enabled();

// Current wall-clock timestamp in Unix nanoseconds (for 2s racily-clean freshness checks).
int64_t std_snapshot_now_ns();

// Computes the full context digest keying a snapshot (binds `std_summary_context` + canonical
// `std_root` path + snapshot format version).
Digest std_snapshot_context_digest(std::string_view std_summary_context,
                                   const std::filesystem::path& std_root);

struct StdSnapshotUnitIndex {
    std::string module_name;
    std::string rel_path; // forward-slash path relative to `std_root`
    std::string runtime_path;
    Digest source_blake3{};
    FileStatMeta stat{};
    int64_t stored_at_ns = 0;
    std::vector<std::string> dep_modules;
    uint32_t source_offset = 0;
    uint32_t source_size = 0;
    uint32_t blob_offset = 0;
    uint32_t blob_size = 0;
};

struct SnapUnitRef {
    std::string module_name; // empty = null
};
struct SnapIfaceRef {
    std::string module_name; // empty = null
    uint32_t iface_idx = 0;
};
struct SnapFnRef {
    std::string module_name; // empty = null
    uint8_t kind = 0;        // 0 = null, 1 = module.functions, 2 = module.synthesized_methods
    uint32_t fn_idx = 0;
};
struct SnapStructRef {
    std::string module_name; // empty = null
    uint32_t struct_idx = 0;
};
struct SnapEnumRef {
    std::string module_name; // empty = null
    uint32_t enum_idx = 0;
};
struct SnapConstRef {
    std::string module_name; // empty = null
    uint32_t const_idx = 0;
};

// Pending cross-unit pointer fixups collected while decoding one unit in isolation (parallel-safe),
// resolved in one pass after `load_program` populates `program.units`.
struct StdSnapshotUnitFixups {
    struct StructDestructorFixup {
        size_t struct_idx = 0;
        SnapFnRef fn;
    };
    struct StructIfaceMethodFixup {
        size_t struct_idx = 0;
        std::string method_name;
        SnapFnRef fn;
        SnapUnitRef home_unit;
    };
    struct StructGenericUnitFixup {
        size_t struct_idx = 0;
        SnapUnitRef unit;
    };
    struct StructClosureFixup {
        size_t struct_idx = 0;
        SnapFnRef fn;
    };
    struct EnumDestructorFixup {
        size_t enum_idx = 0;
        SnapFnRef fn;
    };
    struct EnumGenericUnitFixup {
        size_t enum_idx = 0;
        SnapUnitRef unit;
    };
    struct GenericParamIfaceFixup {
        GenericParam* param = nullptr;
        std::vector<SnapIfaceRef> ifaces;
    };
    struct FnPtrFixup {
        Function* fn = nullptr;
        SnapIfaceRef bound_iface;
        SnapIfaceRef dyn_iface;
        SnapFnRef default_template;
    };
    struct ExprPtrFixup {
        Expr* expr = nullptr;
        SnapIfaceRef bound_iface;
        SnapIfaceRef dyn_iface;
        std::optional<std::pair<SnapFnRef, std::vector<Type>>> instance_call;
        std::vector<std::optional<std::pair<SnapFnRef, std::vector<Type>>>> dyn_slot_calls;
        bool has_dyn_slot_calls = false;
    };

    std::vector<StructDestructorFixup> struct_destructors;
    std::vector<StructIfaceMethodFixup> struct_iface_methods;
    std::vector<StructGenericUnitFixup> struct_generic_units;
    std::vector<StructClosureFixup> struct_closures;
    std::vector<EnumDestructorFixup> enum_destructors;
    std::vector<EnumGenericUnitFixup> enum_generic_units;
    std::vector<std::string> implicit_import_modules;
    // Note: pointers inside `Module` subtrees (`Expr*`, `Function*`, `GenericParam*`) are only
    // recorded after `Module` is moved into its final `Unit` (or via structural indices/re-walk).
    // We store structural path-free fixups by re-binding after move via a compact parallel table
    // or by decoding directly into the target `Unit`'s heap-allocated `Module`!
    // Even simpler: `Module` is moved into `Unit`, which preserves heap-allocated `unique_ptr<Expr>`
    // / `unique_ptr<Stmt>` / `unique_ptr<Function>` / `vector` data pointers (`std::vector` move
    // does NOT reallocate its buffer!). We still record `struct_idx`/`enum_idx`/`fn_idx` safely.
    std::vector<GenericParamIfaceFixup> generic_param_ifaces;
    std::vector<FnPtrFixup> fn_ptrs;
    std::vector<ExprPtrFixup> expr_ptrs;
};

struct StdSnapshotHydration {
    bool any_stale_on_disk = false;
    // Indexed by `program.units` index (only populated for hydrated units).
    std::vector<std::optional<StdSnapshotUnitFixups>> unit_fixups;
};

struct StdSnapshot {
    Digest context_digest{};
    Digest manifest_digest{};
    std::string raw_bytes;
    std::vector<StdSnapshotUnitIndex> units;
    StringUnorderedMap<size_t> by_rel_path;
    StringUnorderedMap<size_t> by_module_name;
    uint32_t prog_offset = 0;
    uint32_t prog_size = 0;

    [[nodiscard]] std::optional<size_t> find_rel_path(std::string_view rel) const {
        if (const auto it = by_rel_path.find(rel); it != by_rel_path.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<size_t> find_module(std::string_view module_name) const {
        if (const auto it = by_module_name.find(module_name); it != by_module_name.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    // Thread-safe: decodes unit `snap_idx` from the authenticated `raw_bytes` buffer into
    // `out_source`, `out_module`, `out_inactive_spans`, and `out_fixups`.
    [[nodiscard]] bool decode_unit(size_t snap_idx, const std::filesystem::path& canonical_path,
                                   Source& out_source, Module& out_module,
                                   std::vector<Span>& out_inactive_spans,
                                   StdSnapshotUnitFixups& out_fixups) const;
};

// Verifies magic, version, flags, size cap, keyed BLAKE3 MAC, context digest, manifest digest,
// and parses the snapshot unit index table. Returns nullopt on any mismatch or corruption.
std::optional<StdSnapshot> parse_std_snapshot(const Digest& secret,
                                              const Digest& expected_context_digest,
                                              std::string bytes,
                                              size_t max_bytes = std_snapshot_max_bytes);

// Verifies that on-disk `full_path` still matches `entry` (stat match outside 2s racily-clean
// window, or full BLAKE3 verification inside the 2s window).
bool verify_std_snapshot_unit_fresh(const StdSnapshotUnitIndex& entry,
                                    const std::filesystem::path& full_path, int64_t now_ns,
                                    FileStatMeta& out_stat);

// Finalizes snapshot hydration after `load_program` finishes:
// - Verifies transitive hydration consistency (if any stdlib file was stale on disk or any
//   dependency of a hydrated unit is not hydrated, clears `snapshot_hydrated` safely).
// - Applies all per-unit pointer fixups and hydrates `Program`-level tables (structures,
//   enumerations, instances, tuples, closure envs, result shapes, layouts, depths, conformances,
//   associated types/consts, conformance methods/homes, sealed_methods, const_functions,
//   non_root_body_checks, has_const_for) filtered strictly to the live hydrated unit set.
// Returns the number of hydrated `shipped_std` units (0 on fallback).
size_t hydrate_std_snapshot_program(Program& program, const StdSnapshot& snapshot);

// Serializes all checked `shipped_std` units & pure-std `Program` tables from `program`
// (optionally union-merging untouched valid units from `existing_to_merge`) into a MAC-signed
// `std.cxmod` byte buffer. Returns nullopt if any unit is un-snapshotable or size exceeds cap.
std::optional<std::string> serialize_std_snapshot(const Digest& secret,
                                                  const Digest& context_digest,
                                                  const Program& program,
                                                  const std::filesystem::path& std_root,
                                                  const StdSnapshot* existing_to_merge = nullptr);

} // namespace crux
