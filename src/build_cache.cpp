#include "build_cache.hpp"

#include "codegen/cgu.hpp"
#include "codegen/pool.hpp"
#include "crux.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace crux {
namespace fs = std::filesystem;
namespace {
// Length-prefixed field: "<decimal size>:<bytes>", so concatenated fields stay unambiguous.
void field(Hasher& hasher, std::string_view bytes) {
    hasher.update(std::to_string(bytes.size()) + ':').update(bytes);
}
void field(Hasher& hasher, const Digest& digest) {
    field(hasher, std::string_view(reinterpret_cast<const char*>(digest.data()), digest.size()));
}
constexpr std::string_view manifest_header = "crux-cgu-manifest 4\n";
constexpr std::string_view manifest_mac_domain = "crux-cgu-manifest-mac-1\n";
constexpr size_t hex_size = 2 * hash_size;

Digest manifest_mac(const Digest& secret, std::string_view body) {
    Hasher hasher(secret);
    hasher.update(manifest_mac_domain).update(body);
    return hasher.digest();
}
// Exactly 64 lower-case hex digits.
std::optional<Digest> parse_hex(std::string_view text) {
    if (text.size() != hex_size) {
        return std::nullopt;
    }
    Digest digest{};
    for (size_t i = 0; i < hash_size; ++i) {
        unsigned value = 0;
        for (size_t j = 0; j < 2; ++j) {
            const char c = text[2 * i + j];
            unsigned nibble = 0;
            if (c >= '0' && c <= '9') {
                nibble = static_cast<unsigned>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                nibble = static_cast<unsigned>(c - 'a' + 10);
            } else {
                return std::nullopt;
            }
            value = value * 16 + nibble;
        }
        digest[i] = static_cast<unsigned char>(value);
    }
    return digest;
}
// Decimal, no sign, no leading zero (except "0" itself), <= object_size_limit.
std::optional<uint64_t> parse_size(std::string_view text) {
    if (text.empty() || text.size() > 13 || (text.size() > 1 && text[0] == '0')) {
        return std::nullopt;
    }
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<uint64_t>(c - '0');
    }
    if (value > object_size_limit) {
        return std::nullopt;
    }
    return value;
}
struct Streamed {
    uint64_t size = 0; // bytes hashed (at most the limit)
    bool more = false; // the file holds bytes past the limit
};
// Streams the first `limit` bytes of a regular file (checked without following a link) into
// `hasher`; nothing when the file is not regular or unreadable. Never reads more than limit + 1.
// `also` (optional) is fed the same bytes (P2 b1: two digests from one read).
std::optional<Streamed> stream_file(Hasher& hasher, const fs::path& file, uint64_t limit,
                                    Hasher* also = nullptr) {
#ifdef _WIN32
    // P2 b1: one handle per file (open without following a link, attribute-tag query, reads in
    // up to 1 MiB blocks) instead of a status call plus an ifstream: Windows file-system calls
    // serialize across threads, and the 1M store check opens ~2000 objects. Same share mode as
    // the ifstream (no FILE_SHARE_DELETE: a concurrent replace waits, as before).
    const HANDLE handle = CreateFileW(
        file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    struct Closer {
        HANDLE handle;
        explicit Closer(HANDLE h) : handle(h) {}
        Closer(const Closer&) = delete;
        Closer& operator=(const Closer&) = delete;
        ~Closer() {
            CloseHandle(handle);
        }
    } closer{handle};
    // symlink_status's "regular file": not a directory, not a symlink / junction reparse point.
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof tag) ||
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
         (tag.ReparseTag == IO_REPARSE_TAG_SYMLINK ||
          tag.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT))) {
        return std::nullopt;
    }
    // One block per thread, reused: a fresh 1 MiB allocation per file is a fresh mapping (page
    // faults + zeroing) on Windows' heap.
    constexpr DWORD block = DWORD{1} << 20;
    thread_local const std::unique_ptr<char[]> buffer(new char[block]);
    Streamed streamed;
    while (streamed.size < limit) {
        const auto want = static_cast<DWORD>(std::min<uint64_t>(block, limit - streamed.size));
        DWORD got = 0;
        if (!ReadFile(handle, buffer.get(), want, &got, nullptr)) {
            return std::nullopt;
        }
        if (got == 0) {
            break;
        }
        streamed.size += got;
        hasher.update(buffer.get(), got);
        if (also) {
            also->update(buffer.get(), got);
        }
    }
    if (streamed.size == limit) {
        char extra = 0;
        DWORD got = 0;
        if (!ReadFile(handle, &extra, 1, &got, nullptr)) {
            return std::nullopt;
        }
        streamed.more = got == 1;
    }
    return streamed;
#else
    std::error_code error;
    if (!fs::is_regular_file(fs::symlink_status(file, error)) || error) {
        return std::nullopt;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::array<char, 65536> buffer{};
    Streamed streamed;
    while (in && streamed.size < limit) {
        const auto want = std::min<uint64_t>(buffer.size(), limit - streamed.size);
        in.read(buffer.data(), static_cast<std::streamsize>(want));
        const auto got = static_cast<uint64_t>(in.gcount());
        if (got == 0) {
            break;
        }
        streamed.size += got;
        hasher.update(buffer.data(), static_cast<size_t>(got));
        if (also) {
            also->update(buffer.data(), static_cast<size_t>(got));
        }
    }
    if (in.bad()) {
        return std::nullopt;
    }
    if (in && streamed.size == limit) {
        char extra = 0;
        streamed.more = static_cast<bool>(in.read(&extra, 1)) && in.gcount() == 1;
    }
    return streamed;
#endif
}
// PF1.a (P-008): the transitive layout of the nominal types `roots` names, as the clones of a
// generic over them see it: per struct / enum (instances included, private ones too) its ABI
// flags, built-in directives, destructor presence and every field / payload name and type, then
// the same for each type those fields reach (through references, pointers, optionals, arrays,
// results and type arguments), each type once, in first-reach order. A private struct's layout
// edit leaves its module's source the only changed input, which an instance placed in another
// unit's CGU (drop glue rooted everywhere, `linkonce_odr`) never folded.
std::string layout_text(const Program& program, const std::vector<std::string>& roots) {
    std::string out;
    std::set<std::string_view> seen;
    std::vector<std::string_view> work(roots.rbegin(), roots.rend());
    const auto directives = [&](const std::vector<BuiltinAnnotation>& list) {
        for (const auto& a : list) {
            out += " @" + a.space + "::" + a.name;
            if (a.number) {
                out += '(' + std::to_string(*a.number) + ')';
            } else if (a.text) {
                out += "(\"" + std::to_string(a.text->size()) + ':' + *a.text + '"';
                for (const auto& more : a.more_texts) {
                    out += ",\"" + std::to_string(more.size()) + ':' + more + '"';
                }
                out += ')';
            }
        }
    };
    const auto user_annotations = [&](const std::vector<UserAnnotation>& list) {
        for (const auto& ua : list) {
            if (!ua.resolved_struct.empty()) {
                out += " @@" + ua.resolved_struct + '=' + ua.canonical_value;
            }
        }
    };
    // H5.4b gates: the written predicate tree (the resolved state is the variant's `inactive`).
    const auto conditions = [&](const auto& self,
                                const std::vector<TargetPredicate>& list) -> void {
        for (const auto& p : list) {
            out += " ?" + std::to_string(static_cast<int>(p.kind)) + '(' +
                   std::to_string(p.predicate.size()) + ':' + p.predicate + '=' +
                   std::to_string(p.value.size()) + ':' + p.value;
            self(self, p.children);
            out += ')';
        }
    };
    const auto reach = [&](const auto& self, const Type& t) -> void {
        if (t.form == Type::Named) {
            work.emplace_back(t.name.str());
        }
        if (t.element) {
            self(self, *t.element);
        }
        if (t.error) {
            self(self, *t.error);
        }
        if (t.params) {
            for (const auto& p : *t.params) {
                self(self, p);
            }
        }
    };
    while (!work.empty()) {
        const std::string_view name = work.back();
        work.pop_back();
        if (!seen.insert(name).second) {
            continue;
        }
        const std::string key(name);
        if (const auto s = program.structures->find(key); s != program.structures->end()) {
            const auto& structure = *s->second;
            out += "struct " + key + " c=" + std::to_string(structure.c_layout) +
                   " u=" + std::to_string(structure.c_union) +
                   " linear=" + std::to_string(structure.linear) +
                   " distinct=" + std::to_string(structure.distinct) +
                   " drop=" + std::to_string(structure.has_destructor());
            directives(structure.annotations);
            user_annotations(structure.user_annotations);
            out += " {";
            const size_t mark = work.size();
            // Field defaults stay out: each is a hidden module constant (default_constant_name)
            // read by the literal that omits the field, so it is a callee / interface_text input
            // of the unit naming it; a generic body cannot name a type argument's defaults
            // (docs/audits/2026-11-19-p1c-cache-security.md row 29 addendum, "Consts").
            for (const auto& field : structure.fields) {
                out += field.name + ':' + field.type.name.str();
                directives(field.annotations);
                user_annotations(field.user_annotations);
                out += ';';
                reach(reach, field.type);
            }
            for (const auto& argument : structure.instance_args) {
                reach(reach, argument);
            }
            std::reverse(work.begin() + static_cast<std::ptrdiff_t>(mark), work.end());
            out += "}\n";
        } else if (const auto e = program.enumerations->find(key);
                   e != program.enumerations->end()) {
            const auto& enumeration = *e->second;
            auto wide_str = [](Wide v) {
                if (v == 0) {
                    return std::string("0");
                }
                const bool neg = v < 0;
                std::string digits;
                for (; v != 0; v /= 10) {
                    auto d = static_cast<int>(v % 10);
                    digits.push_back(static_cast<char>('0' + (d < 0 ? -d : d)));
                }
                if (neg) {
                    digits.push_back('-');
                }
                return std::string(digits.rbegin(), digits.rend());
            };
            out += "enum " + key + " linear=" + std::to_string(enumeration.linear) +
                   " ref=" + std::to_string(enumeration.ref_enum) +
                   " drop=" + std::to_string(enumeration.has_destructor());
            if (enumeration.repr_type) {
                out += " repr=" + enumeration.repr_type->name.str();
            }
            conditions(conditions, enumeration.target_conditions);
            user_annotations(enumeration.user_annotations);
            out += " {";
            const size_t mark = work.size();
            for (const auto& variant : enumeration.variants) {
                out += variant.name + (variant.wraps ? " wraps" : "");
                if (variant.has_discriminant) {
                    out += '=' + wide_str(variant.discriminant_value);
                }
                if (variant.inactive) {
                    out += " off";
                }
                conditions(conditions, variant.target_conditions);
                user_annotations(variant.user_annotations);
                out += '{';
                for (const auto& field : variant.fields) {
                    out += field.name + ':' + field.type.name.str();
                    user_annotations(field.user_annotations);
                    out += ';';
                    reach(reach, field.type);
                }
                out += '}';
            }
            for (const auto& argument : enumeration.instance_args) {
                reach(reach, argument);
            }
            std::reverse(work.begin() + static_cast<std::ptrdiff_t>(mark), work.end());
            out += "}\n";
        }
    }
    return out;
}
} // namespace

std::string unit_input_digest(const Program& program, size_t index, uint64_t* source_bytes_hashed) {
    const auto& unit = *program.units.at(index);
    const auto& text = unit.source->text;
    if (source_bytes_hashed) {
        *source_bytes_hashed += text.size();
    }
    Hasher hasher;
    hasher.update("crux-cgu-unit-4\n"); // 4: import surfaces (P2 b5), 3: R5.3d
    field(hasher, unit.source->path);
    field(hasher, unit.package_id);
    field(hasher, unit.runtime_path);
    field(hasher, unit.module.name);
    field(hasher, hash_bytes(text));
    // L4 (D642): each embedded file's path and bytes, so an edit rebuilds the unit. Only
    // units that embed add fields, so every other key stays as before.
    if (!unit.embedded.empty()) {
        field(hasher, "embeds=" + std::to_string(unit.embedded.size()));
        for (const auto& file : unit.embedded) {
            if (source_bytes_hashed) {
                *source_bytes_hashed += file.bytes.size();
            }
            field(hasher, file.path);
            field(hasher, hash_bytes(file.bytes));
        }
    }
    // H5.3a slice 2 (D-H5.8): the build evaluations its selection read, so a profile /
    // feature toggle misses exactly the units whose selection it can change.
    if (!unit.module.condition_inputs.empty()) {
        field(hasher, "conditions=" + std::to_string(unit.module.condition_inputs.size()));
        for (const auto& input : unit.module.condition_inputs) {
            field(hasher, input);
        }
    }
    // R5.3d: what each symbol import resolves to (a facade rebinding changes it while
    // the importer's text and every imported interface stay the same).
    field(hasher, imported_symbol_identities(program, index, false));
    const auto imports = deep_import_order(program, index);
    field(hasher, std::to_string(imports.size()));
    for (auto import : imports) {
        const auto& imported = *program.units[import];
        field(hasher, imported.module.name);
        field(hasher, imported.package_id);
        field(hasher, interface_surface_hash(program, import));
    }
    const auto digest = hasher.digest();
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

UnitInputs::UnitInputs(const Program& program, uint64_t* source_bytes_hashed,
                       const std::vector<std::string>* precomputed)
    : program(program), source_bytes_hashed(source_bytes_hashed), precomputed(precomputed),
      inputs(program.units.size()) {}
const std::string& UnitInputs::operator()(size_t unit) {
    auto& slot = inputs.at(unit);
    if (!slot) {
        if (precomputed && unit < precomputed->size()) {
            slot.emplace((*precomputed)[unit]);
        } else {
            slot.emplace(unit_input_digest(program, unit, source_bytes_hashed));
        }
    }
    return *slot;
}

std::vector<std::string> unit_input_digests(const Program& program, size_t workers,
                                            uint64_t* source_bytes_hashed) {
    const size_t count = program.units.size();
    // interface_surface_hash memoizes into the program (not thread-safe): fill it here, so each
    // worker's lookups below only read it. A surface folds the named units already memoized, so
    // the fill order is the serial unit_input_digest loop's (every caller then sees one value).
    for (size_t i = 0; i < count; ++i) {
        for (auto import : deep_import_order(program, i)) {
            (void)interface_surface_hash(program, import);
        }
    }
    std::vector<std::string> digests(count);
    std::vector<uint64_t> bytes(count, 0);
    const auto escaped = run_pool(workers, count, [&](size_t i) {
        digests[i] = unit_input_digest(program, i, &bytes[i]);
        return true;
    });
    for (const auto& error : escaped) {
        if (error) {
            std::rethrow_exception(error);
        }
    }
    if (source_bytes_hashed) {
        for (const auto b : bytes) {
            *source_bytes_hashed += b;
        }
    }
    return digests;
}

std::vector<Digest> cgu_keys(const Digest& secret, const CguKeyContext& context,
                             const Program& program, const Partition& cgus,
                             UnitInputs& unit_input) {
    Hasher base(secret);
    // 14: Phase 2 reachability pruning (key reach=1/0, CGU fns list, and statics flag).
    // 13: split Slice<T>/SliceMut<T> (ptr, i64) param ABI with alias/align attributes.
    // 12: R10 CGU bucketing + opt-level CGU strategies (cross_unit_inline keyed explicitly).
    // 11: entry CGU test/bench table & startup hooks (V-003), 10: user annotations (UA.1), 9:
    // owned instances (P2 b7), 8: O2 CGU strategy (P2 a3, on top of b5; a4: copies keyed by
    // copy_key), 7: early cutoff (P2 b5), 5: PF1.a layouts.
    base.update("crux-cgu-14\n");
    field(base, context.build_id);
    field(base, context.llvm_identity);
    field(base, context.target_json);
    field(base, context.triple);
    field(base, context.option.substr(1));
    if (context.option != "-O0") {
        // P2 a3: one whole-program CGU, or unit CGUs importing small callee bodies.
        field(base, "cgus=" + context.cgus);
    }
    field(base, context.trace_resources ? "trace=1" : "trace=0");
    field(base, context.emit_llvm ? "emit_llvm=1" : "emit_llvm=0");
    field(base, "debug=" + context.debug);
    field(base, context.remap);
    if (!context.sanitize.empty()) {
        field(base, "sanitize=" + context.sanitize);
    }
    if (!context.unsafe_checks.empty()) {
        field(base, "unsafe-checks=" + context.unsafe_checks);
    }
    if (!context.library.empty()) {
        field(base, "library=" + context.library);
    }
    if (!context.lto.empty()) {
        field(base, "lto=" + context.lto);
    }
    // P2 b7 (D-P2.49): a CGU calling owned instances declares them instead of holding copies.
    field(base, cgus.instances_owned ? "instances=owned" : "instances=copies");
    field(base, cgus.cross_unit_inline ? "cross_unit=1" : "cross_unit=0");
    field(base, cgus.reachability_pruned ? "reach=1" : "reach=0");
    std::vector<Digest> keys;
    keys.reserve(cgus.cgus.size());
    for (const auto& cgu : cgus.cgus) {
        Hasher hasher = base;
        if (cgu.whole_program) {
            field(hasher, "whole_program");
            field(hasher, std::to_string(program.order.size()));
            for (auto index : program.order) {
                field(hasher, unit_input(index));
            }
            field(hasher, cgu.statics ? "statics=1" : "statics=0");
            field(hasher, "fns=" + std::to_string(cgu.fns.size()));
            for (const auto& f : cgu.fns) {
                field(hasher, f.function->link_name);
            }
        } else {
            field(hasher, "unit");
            field(hasher, unit_input(cgu.unit));
            // P2 b7: an instance shard defines exactly these instances (link-name order); Phase 2:
            // unit CGUs lower only their reachable subset of functions, so hash cgu.fns + statics.
            if (cgu.instances) {
                field(hasher, "instances=" + std::to_string(cgu.fns.size()));
            } else {
                field(hasher, cgu.statics ? "statics=1" : "statics=0");
                field(hasher, "fns=" + std::to_string(cgu.fns.size()));
            }
            for (const auto& f : cgu.fns) {
                field(hasher, f.function->link_name);
            }
            // D116 (R4c c4): the source of each unit whose generic bodies this CGU's instances
            // clone, so editing a provider's body rebuilds every user (coarse: a body hash is P2).
            field(hasher, "providers=" + std::to_string(cgu.providers.size()));
            for (auto index : cgu.providers) {
                field(hasher, unit_input(index));
            }
            // PF1.a (P-008): the transitive layout of the instances' type arguments.
            if (!cgu.layout_types.empty()) {
                const auto layouts = layout_text(program, cgu.layout_types);
                if (auto* counter = unit_input.bytes_hashed()) {
                    *counter += layouts.size();
                }
                field(hasher, "layouts");
                field(hasher, hash_bytes(layouts));
            }
            if (cgu.entry && !program.units.empty()) {
                if (context.test_build || context.bench_build) {
                    const auto& root = *program.units[0];
                    field(hasher, context.bench_build ? "entry-benches" : "entry-tests");
                    for (const auto& unit : program.units) {
                        if (unit->shipped_std || unit->package_id != root.package_id) {
                            continue;
                        }
                        for (const auto& f : unit->module.functions) {
                            if (context.test_build && f.test) {
                                field(hasher, "t");
                                field(hasher, unit->module.name);
                                field(hasher, f.link_name);
                                field(hasher, f.test_panics);
                                field(hasher, f.test_name);
                                field(hasher, f.test_serial ? "1" : "0");
                                for (const auto& tag : f.test_tags) {
                                    field(hasher, "tag");
                                    field(hasher, tag);
                                }
                            } else if ((context.test_build || context.bench_build) && f.bench) {
                                field(hasher, "b");
                                field(hasher, unit->module.name);
                                field(hasher, f.link_name);
                                field(hasher, f.test_name);
                            }
                        }
                    }
                } else if (context.library.empty()) {
                    const bool posix =
                        program.target && std::string_view{program.target->os} != "windows";
                    bool args = false, ignore_sigpipe = false, main_thread = false,
                         executable = false;
                    for (const auto& unit : program.units) {
                        if (unit->shipped_std) {
                            const std::string_view name = unit->module.name;
                            args = args || (posix && name == "std.env");
                            ignore_sigpipe =
                                ignore_sigpipe ||
                                (posix && (name == "std.io" || name.starts_with("std.io.")));
                            main_thread = main_thread || name == "std.thread";
                            executable =
                                executable || name == "std.crash" || name == "std.os.signal";
                        }
                    }
                    std::string panic_hook;
                    bool panic_hook_external = false;
                    for (const auto& unit : program.units) {
                        for (const auto& f : unit->module.functions) {
                            if (f.panic_hook) {
                                panic_hook = f.link_name;
                                panic_hook_external = std::none_of(
                                    cgu.fns.begin(), cgu.fns.end(),
                                    [&](const auto& entry) { return entry.function == &f; });
                                break;
                            }
                        }
                        if (!panic_hook.empty()) {
                            break;
                        }
                    }
                    field(hasher, "entry-hooks");
                    field(hasher, std::string(1, args ? '1' : '0') + (ignore_sigpipe ? '1' : '0') +
                                      (main_thread ? '1' : '0') + (executable ? '1' : '0') +
                                      (panic_hook_external ? '1' : '0'));
                    field(hasher, panic_hook);
                }
            }
        }
        field(hasher, cgu.entry ? "entry=1" : "entry=0");
        field(hasher, std::to_string(cgu.bucket) + '/' + std::to_string(cgu.buckets));
        keys.push_back(hasher.digest());
    }
    return keys;
}

Digest copy_key(const Digest& secret, const Digest& base, const Program& program,
                const Partition& cgus, const std::vector<std::string>& callees,
                UnitInputs& inputs) {
    Hasher hasher(secret);
    hasher.update("crux-cgu-copy-1\n");
    field(hasher, base);
    field(hasher, std::to_string(callees.size()));
    for (const auto& name : callees) {
        field(hasher, name);
        const auto found = cgus.functions.find(name);
        const auto unit = found == cgus.functions.end() ? cgus.function_units.end()
                                                        : cgus.function_units.find(found->second);
        if (unit == cgus.function_units.end()) {
            field(hasher, "unknown"); // the program no longer has it: never a recorded answer
            continue;
        }
        const Function& f = *found->second;
        const auto from = copied_from(cgus, f);
        if (!from) {
            // A call to the external symbol: only its signature (and the callee's flags the
            // call reads) is lowered here, all on the unit's interface surface.
            field(hasher, "call");
            field(hasher, interface_surface_hash(program, unit->second));
            continue;
        }
        // A copy lowers the body with its unit's context (private items, imports' surfaces).
        field(hasher, "copy");
        field(hasher, inputs(*from));
        if (f.instance) {
            // PF1.a: the clone's code depends on its type arguments' layouts.
            const auto index = cgus.instance_indices.find(&f);
            const auto layouts =
                index != cgus.instance_indices.end() &&
                        index->second < cgus.instance_layout_types.size()
                    ? layout_text(program, cgus.instance_layout_types[index->second])
                    : std::string();
            if (auto* counter = inputs.bytes_hashed()) {
                *counter += layouts.size();
            }
            field(hasher, hash_bytes(layouts));
        }
    }
    return hasher.digest();
}

Digest product_digest(const Digest& secret, std::string_view bytes) {
    Hasher hasher(secret);
    hasher.update("crux-file-1\n").update(bytes);
    return hasher.digest();
}
std::optional<FileDigest> file_product_digest(const Digest& secret, const fs::path& file,
                                              uint64_t limit) {
    Hasher hasher(secret);
    hasher.update("crux-file-1\n");
    const auto streamed = stream_file(hasher, file, limit);
    if (!streamed || streamed->more) {
        return std::nullopt;
    }
    return FileDigest{hasher.digest(), streamed->size};
}
std::optional<Digest> executable_record(const Digest& secret, std::string_view link_identity,
                                        const std::vector<Digest>& keys, const fs::path& executable,
                                        FileDigest* product) {
    Hasher hasher(secret);
    hasher.update("crux-exe-1\n");
    field(hasher, link_identity);
    field(hasher, std::to_string(keys.size()));
    for (const auto& key : keys) {
        field(hasher, key);
    }
    Hasher file(secret);
    file.update("crux-file-1\n");
    // No size limit: a large executable must not fail every build.
    const auto streamed = stream_file(hasher, executable, UINT64_MAX, product ? &file : nullptr);
    if (!streamed) {
        return std::nullopt;
    }
    if (product) {
        *product = FileDigest{file.digest(), streamed->size};
    }
    return hasher.digest();
}
bool digest_equal(const Digest& a, const Digest& b) {
    unsigned char difference = 0;
    for (size_t i = 0; i < hash_size; ++i) {
        difference = static_cast<unsigned char>(difference | (a[i] ^ b[i]));
    }
    return difference == 0;
}

std::optional<std::string> format_manifest(const Digest& secret, const Manifest& manifest) {
    if (manifest.cgus.size() > manifest_entry_limit) {
        return std::nullopt;
    }
    std::string body;
    body.reserve(manifest.cgus.size() * (4 + 2 * hex_size + 16) + 4 + hex_size + 1);
    for (const auto& entry : manifest.cgus) {
        body += "cgu " + to_hex(entry.key) + ' ' + to_hex(entry.digest) + ' ' +
                std::to_string(entry.size) + '\n';
    }
    body += "exe " + to_hex(manifest.executable) + '\n';
    return std::string(manifest_header) + "mac " + to_hex(manifest_mac(secret, body)) + '\n' + body;
}
size_t manifest_retention(size_t cgus) {
    constexpr size_t floor = 4096, ceiling = manifest_retention_ceiling;
    return std::min(ceiling, std::max(floor, cgus > ceiling ? ceiling : 4 * cgus));
}
Manifest next_manifest(const std::vector<ManifestEntry>& current, const Digest& executable,
                       const Manifest* previous) {
    Manifest next;
    next.executable = executable;
    // Keys are distinct per CGU (the unit path is keyed); a repeat would make the manifest
    // unreadable (parse_manifest refuses duplicates), so only the first is kept.
    std::map<Digest, bool> kept;
    for (const auto& entry : current) {
        if (kept.emplace(entry.key, true).second) {
            next.cgus.push_back(entry);
        }
    }
    if (previous) {
        const size_t retention = manifest_retention(next.cgus.size());
        for (const auto& entry : previous->cgus) {
            if (next.cgus.size() >= retention) {
                break;
            }
            if (kept.emplace(entry.key, true).second) {
                next.cgus.push_back(entry);
            }
        }
    }
    return next;
}
std::optional<Manifest> parse_manifest(const Digest& secret, std::string_view bytes,
                                       size_t max_entries) {
    max_entries = std::min(max_entries, manifest_entry_limit);
    if (bytes.size() > manifest_size_bound(max_entries) || !bytes.starts_with(manifest_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(manifest_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_size + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_size] != '\n') {
        return std::nullopt;
    }
    const auto recorded = parse_hex(bytes.substr(mac_tag.size(), hex_size));
    if (!recorded) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_size + 1);
    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!digest_equal(*recorded, manifest_mac(secret, bytes))) {
        return std::nullopt;
    }
    Manifest manifest;
    std::map<Digest, bool> seen;
    while (true) {
        const auto end = bytes.find('\n');
        if (end == std::string_view::npos) {
            return std::nullopt;
        }
        const auto line = bytes.substr(0, end);
        bytes.remove_prefix(end + 1);
        if (line.starts_with("exe ")) {
            const auto executable = parse_hex(line.substr(4));
            if (!executable || !bytes.empty()) {
                return std::nullopt;
            }
            manifest.executable = *executable;
            return manifest;
        }
        // "cgu " + key + ' ' + digest + ' ' + size
        constexpr size_t fixed = 4 + hex_size + 1 + hex_size + 1;
        if (!line.starts_with("cgu ") || line.size() <= fixed || line[4 + hex_size] != ' ' ||
            line[fixed - 1] != ' ' || manifest.cgus.size() >= max_entries) {
            return std::nullopt;
        }
        const auto key = parse_hex(line.substr(4, hex_size));
        const auto digest = parse_hex(line.substr(4 + hex_size + 1, hex_size));
        const auto size = parse_size(line.substr(fixed));
        if (!key || !digest || !size || !seen.emplace(*key, true).second) {
            return std::nullopt;
        }
        manifest.cgus.push_back({*key, *digest, *size});
    }
}
std::optional<Manifest> read_manifest(const Digest& secret, const fs::path& file,
                                      size_t max_entries) {
    max_entries = std::min(max_entries, manifest_entry_limit);
    try {
        const auto read = read_bounded(file, manifest_size_bound(max_entries));
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        return parse_manifest(secret, read.text, max_entries);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

namespace {
constexpr std::string_view copies_header = "crux-cgu-copies 1\n";
Digest copies_mac(const Digest& secret, std::string_view body) {
    Hasher hasher(secret);
    hasher.update("crux-cgu-copies-mac-1\n").update(body);
    return hasher.digest();
}
// "base " + hex + ' ' + count + '\n', then "fn " + name + '\n' per callee.
size_t copy_record_size(const CopyRecord& record) {
    size_t size = 5 + hex_size + 1 + std::to_string(record.callees.size()).size() + 1;
    for (const auto& name : record.callees) {
        size += 3 + name.size() + 1;
    }
    return size;
}
// A record format_copies can write and parse_copies reads back: names strictly ascending,
// non-empty, no '\n'.
bool well_formed(const CopyRecord& record) {
    for (size_t i = 0; i < record.callees.size(); ++i) {
        const auto& name = record.callees[i];
        if (name.empty() || name.find('\n') != std::string::npos ||
            (i > 0 && !(record.callees[i - 1] < name))) {
            return false;
        }
    }
    return true;
}
} // namespace
size_t copies_size_bound(size_t cgus) {
    constexpr size_t floor = size_t{16} << 20, per_cgu = size_t{64} << 10;
    const size_t limit = std::numeric_limits<size_t>::max() / per_cgu;
    return std::max(floor, (cgus > limit ? limit : cgus) * per_cgu);
}
std::string format_copies(const Digest& secret, const std::vector<CopyRecord>& records) {
    std::string body;
    for (const auto& record : records) {
        body += "base " + to_hex(record.base) + ' ' + std::to_string(record.callees.size()) + '\n';
        for (const auto& name : record.callees) {
            body += "fn ";
            body += name;
            body += '\n';
        }
    }
    return std::string(copies_header) + "mac " + to_hex(copies_mac(secret, body)) + '\n' + body;
}
std::optional<std::vector<CopyRecord>> next_copies(const std::vector<CopyRecord>& current,
                                                   const std::vector<CopyRecord>* previous,
                                                   size_t cgus) {
    const size_t bound = copies_size_bound(cgus);
    size_t size = copies_header.size() + 4 + hex_size + 1;
    std::vector<CopyRecord> next;
    std::set<Digest> kept;
    for (const auto& record : current) {
        // A repeated base (never: the unit path is keyed) or a name the grammar cannot hold
        // would make the file unreadable, so neither is written.
        if (!well_formed(record) || !kept.insert(record.base).second) {
            continue;
        }
        size += copy_record_size(record);
        next.push_back(record);
    }
    if (size > bound) {
        return std::nullopt;
    }
    if (previous) {
        const size_t retention = manifest_retention(cgus);
        for (const auto& record : *previous) {
            if (next.size() >= retention) {
                break;
            }
            const size_t more = copy_record_size(record);
            if (size + more > bound) {
                break;
            }
            if (well_formed(record) && kept.insert(record.base).second) {
                size += more;
                next.push_back(record);
            }
        }
    }
    return next;
}
std::optional<std::vector<CopyRecord>> parse_copies(const Digest& secret, std::string_view bytes,
                                                    size_t max_bytes) {
    if (bytes.size() > max_bytes || !bytes.starts_with(copies_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(copies_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_size + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_size] != '\n') {
        return std::nullopt;
    }
    const auto recorded = parse_hex(bytes.substr(mac_tag.size(), hex_size));
    if (!recorded) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_size + 1);
    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!digest_equal(*recorded, copies_mac(secret, bytes))) {
        return std::nullopt;
    }
    std::vector<CopyRecord> records;
    std::set<Digest> seen;
    const auto next_line = [&]() -> std::optional<std::string_view> {
        const auto end = bytes.find('\n');
        if (end == std::string_view::npos) {
            return std::nullopt;
        }
        const auto line = bytes.substr(0, end);
        bytes.remove_prefix(end + 1);
        return line;
    };
    while (!bytes.empty()) {
        // "base " + key + ' ' + count
        const auto line = next_line();
        constexpr size_t fixed = 5 + hex_size + 1;
        if (!line || !line->starts_with("base ") || line->size() <= fixed ||
            (*line)[fixed - 1] != ' ') {
            return std::nullopt;
        }
        const auto base = parse_hex(line->substr(5, hex_size));
        // A count is bounded by the bytes left (each name line takes >= 5), so a forged count
        // never reserves or loops past the file.
        const auto count = parse_size(line->substr(fixed));
        if (!base || !count || *count > bytes.size() / 5 || !seen.insert(*base).second) {
            return std::nullopt;
        }
        CopyRecord record{*base, {}};
        record.callees.reserve(static_cast<size_t>(*count));
        for (uint64_t i = 0; i < *count; ++i) {
            const auto name = next_line();
            if (!name || !name->starts_with("fn ") || name->size() == 3) {
                return std::nullopt;
            }
            const auto text = name->substr(3);
            if (!record.callees.empty() && !(record.callees.back() < text)) {
                return std::nullopt;
            }
            record.callees.emplace_back(text);
        }
        records.push_back(std::move(record));
    }
    return records;
}
std::optional<std::vector<CopyRecord>> read_copies(const Digest& secret, const fs::path& file,
                                                   size_t max_bytes) {
    try {
        const auto read = read_bounded(file, max_bytes);
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        return parse_copies(secret, read.text, max_bytes);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::string probe_path_bytes(const fs::path& path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}
std::string directory_listing_probe(const fs::path& dir) {
    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    if (ec) {
        return "!";
    }
    std::vector<std::string> items;
    for (; it != fs::directory_iterator(); it.increment(ec)) {
        if (ec) {
            return "!";
        }
        std::error_code st_ec;
        const auto st = it->symlink_status(st_ec);
        char tag = 'o';
        if (!st_ec) {
            if (fs::is_symlink(st)) {
                tag = 's';
            } else if (fs::is_directory(st)) {
                tag = 'd';
            } else if (fs::is_regular_file(st)) {
                tag = 'f';
            }
        }
        std::string key = probe_path_bytes(it->path().filename());
        key.push_back('\0');
        key.push_back(tag);
        items.push_back(std::move(key));
    }
    if (items.empty()) {
        return "!empty";
    }
    std::sort(items.begin(), items.end());
    Hasher hasher;
    for (const auto& item : items) {
        field(hasher, item);
    }
    return hasher.hex_digest();
}
namespace {
bool path_exact_case(const fs::path& path) {
    const auto fname = path.filename();
    if (fname.empty() || fname == "." || fname == "..") {
        return true;
    }
#ifdef _WIN32
    const auto& native = fname.native();
    if (native.find_first_of(L"*?") == std::wstring::npos) {
        WIN32_FIND_DATAW data{};
        const HANDLE handle = FindFirstFileW(path.c_str(), &data);
        if (handle != INVALID_HANDLE_VALUE) {
            FindClose(handle);
            return std::wstring_view(data.cFileName) == native;
        }
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return false;
        }
        return true;
    }
#endif
    const auto parent = path.parent_path();
    if (parent.empty()) {
        return true;
    }
    std::error_code dir_err;
    fs::directory_iterator it(parent, dir_err);
    for (const fs::directory_iterator end; !dir_err && it != end; it.increment(dir_err)) {
        if (it->path().filename() == fname) {
            return true;
        }
    }
    return static_cast<bool>(dir_err);
}
} // namespace

std::string evaluate_probe(const InputProbe& probe) {
    try {
        const fs::path path(
            std::u8string(reinterpret_cast<const char8_t*>(probe.path.data()), probe.path.size()));
        std::error_code error;
        const auto flag = [&](bool value) { return error ? std::string("!") : value ? "1" : "0"; };
        switch (probe.kind) {
        case InputProbe::Exists: {
            const bool value = fs::exists(path, error);
            if (error) {
                return "!";
            }
            return flag(value && path_exact_case(path));
        }
        case InputProbe::Regular: {
            const bool value = fs::is_regular_file(path, error);
            return flag(value);
        }
        case InputProbe::Directory: {
            const bool value = fs::is_directory(path, error);
            return flag(value);
        }
        case InputProbe::Canonical: {
            const auto value = fs::canonical(path, error);
            return error ? "!" : probe_path_bytes(value);
        }
        case InputProbe::WeaklyCanonical: {
            const auto value = fs::weakly_canonical(path, error);
            return error ? "!" : probe_path_bytes(value);
        }
        case InputProbe::Equivalent: {
            const fs::path other(std::u8string(reinterpret_cast<const char8_t*>(probe.other.data()),
                                               probe.other.size()));
            const bool value = fs::equivalent(path, other, error);
            return flag(value);
        }
        case InputProbe::DirListing: {
            return directory_listing_probe(path);
        }
        }
    } catch (const std::exception&) {
        // A path the host cannot represent: never equal to a recorded result ("0", "1", "!" or
        // an absolute path).
        return "#";
    }
    return "!";
}

namespace {
constexpr std::string_view input_header = "crux-input-manifest 1\n";
constexpr std::string_view input_mac_domain = "crux-input-manifest-mac-1\n";
Digest input_mac(const Digest& secret, std::string_view body) {
    Hasher hasher(secret);
    hasher.update(input_mac_domain).update(body);
    return hasher.digest();
}
void put_field(std::string& out, std::string_view bytes) {
    out += std::to_string(bytes.size());
    out += ':';
    out += bytes;
}
bool probe_kind(char c) {
    return c == InputProbe::Exists || c == InputProbe::Regular || c == InputProbe::Directory ||
           c == InputProbe::Canonical || c == InputProbe::WeaklyCanonical ||
           c == InputProbe::Equivalent || c == InputProbe::DirListing;
}
// Strict reader over the authenticated body: every token is consumed exactly or the whole
// manifest is refused.
struct InputReader {
    std::string_view rest;
    bool literal(std::string_view text) {
        if (!rest.starts_with(text)) {
            return false;
        }
        rest.remove_prefix(text.size());
        return true;
    }
    std::optional<Digest> hex() {
        if (rest.size() < hex_size) {
            return std::nullopt;
        }
        auto value = parse_hex(rest.substr(0, hex_size));
        rest.remove_prefix(hex_size);
        return value;
    }
    // A decimal (parse_size grammar) ended by `end`.
    std::optional<uint64_t> number(char end) {
        const auto stop = rest.find(end);
        if (stop == std::string_view::npos) {
            return std::nullopt;
        }
        auto value = parse_size(rest.substr(0, stop));
        rest.remove_prefix(stop + 1);
        return value;
    }
    std::optional<std::string> field() {
        const auto size = number(':');
        if (!size || *size > rest.size()) {
            return std::nullopt;
        }
        std::string value(rest.substr(0, static_cast<size_t>(*size)));
        rest.remove_prefix(static_cast<size_t>(*size));
        return value;
    }
};
} // namespace

size_t input_manifest_size_bound() {
    return metadata_size_limit();
}
Digest input_context(const Digest& secret, const std::vector<std::string>& fields) {
    Hasher hasher(secret);
    hasher.update("crux-input-context-1\n");
    field(hasher, std::to_string(fields.size()));
    for (const auto& value : fields) {
        field(hasher, value);
    }
    return hasher.digest();
}
std::optional<std::string> format_input_manifest(const Digest& secret,
                                                 const InputManifest& manifest, size_t max_bytes) {
    std::string body = "context " + to_hex(manifest.context) + "\noutput ";
    put_field(body, manifest.output);
    body += "\ncgus " + to_hex(manifest.cgu_manifest) + ' ' + std::to_string(manifest.cgu_count) +
            "\nexe " + to_hex(manifest.executable) + '\n';
    for (const auto& file : manifest.files) {
        if (file.size > object_size_limit) {
            return std::nullopt;
        }
        body += "file " + to_hex(file.digest) + ' ' + std::to_string(file.size) + ' ';
        put_field(body, file.path);
        body += '\n';
        if (body.size() > max_bytes) {
            return std::nullopt;
        }
    }
    for (const auto& probe : manifest.probes) {
        body += "probe ";
        body += static_cast<char>(probe.kind);
        body += ' ';
        put_field(body, probe.path);
        body += ' ';
        put_field(body, probe.other);
        body += ' ';
        put_field(body, probe.result);
        body += '\n';
        if (body.size() > max_bytes) {
            return std::nullopt;
        }
    }
    body += "end\n";
    auto text = std::string(input_header) + "mac " + to_hex(input_mac(secret, body)) + '\n' + body;
    if (text.size() > max_bytes || manifest.files.empty() ||
        manifest.cgu_count > manifest_entry_limit) {
        return std::nullopt;
    }
    return text;
}
std::optional<InputManifest> parse_input_manifest(const Digest& secret, std::string_view bytes,
                                                  size_t max_bytes) {
    if (bytes.size() > max_bytes || !bytes.starts_with(input_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(input_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_size + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_size] != '\n') {
        return std::nullopt;
    }
    const auto recorded = parse_hex(bytes.substr(mac_tag.size(), hex_size));
    if (!recorded) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_size + 1);
    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!digest_equal(*recorded, input_mac(secret, bytes))) {
        return std::nullopt;
    }
    InputReader in{bytes};
    InputManifest manifest;
    auto context = in.literal("context ") ? in.hex() : std::nullopt;
    if (!context || !in.literal("\noutput ")) {
        return std::nullopt;
    }
    auto output = in.field();
    auto cgus = output && in.literal("\ncgus ") ? in.hex() : std::nullopt;
    auto count = cgus && in.literal(" ") ? in.number('\n') : std::nullopt;
    auto executable = count && in.literal("exe ") ? in.hex() : std::nullopt;
    if (!executable || !in.literal("\n") || *count > manifest_entry_limit) {
        return std::nullopt;
    }
    manifest.context = *context;
    manifest.output = std::move(*output);
    manifest.cgu_manifest = *cgus;
    manifest.cgu_count = *count;
    manifest.executable = *executable;
    while (in.literal("file ")) {
        auto digest = in.hex();
        auto size = digest && in.literal(" ") ? in.number(' ') : std::nullopt;
        auto path = size ? in.field() : std::nullopt;
        if (!path || !in.literal("\n")) {
            return std::nullopt;
        }
        manifest.files.push_back({std::move(*path), *size, *digest});
    }
    if (manifest.files.empty()) {
        return std::nullopt;
    }
    while (in.literal("probe ")) {
        if (in.rest.size() < 2 || !probe_kind(in.rest[0]) || in.rest[1] != ' ') {
            return std::nullopt;
        }
        InputProbe probe;
        probe.kind = static_cast<InputProbe::Kind>(in.rest[0]);
        in.rest.remove_prefix(2);
        auto path = in.field();
        auto other = path && in.literal(" ") ? in.field() : std::nullopt;
        auto result = other && in.literal(" ") ? in.field() : std::nullopt;
        if (!result || !in.literal("\n")) {
            return std::nullopt;
        }
        probe.path = std::move(*path);
        probe.other = std::move(*other);
        probe.result = std::move(*result);
        manifest.probes.push_back(std::move(probe));
    }
    if (!in.literal("end\n") || !in.rest.empty()) {
        return std::nullopt;
    }
    return manifest;
}
std::optional<InputManifest> read_input_manifest(const Digest& secret, const fs::path& file,
                                                 size_t max_bytes) {
    try {
        const auto read = read_bounded(file, max_bytes);
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        return parse_input_manifest(secret, read.text, max_bytes);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

ObjectStore::ObjectStore(fs::path directory, const Digest& secret)
    : directory_(std::move(directory)), secret_(secret) {}
fs::path ObjectStore::path(const Digest& key) const {
    return directory_ / (to_hex(key) + ".o");
}
bool ObjectStore::get(const Digest& key, const Digest& digest, uint64_t size) const {
    const auto file = path(key);
    // Size guard: the recorded size while reading (the first `size` bytes are hashed and nothing
    // may follow them), so a grown, truncated or swapped file is refused and at most size + 1
    // bytes are ever read. stream_file refuses a link or any non-regular file (P2 b1: no separate
    // status / size calls before it; the store check opens every reused object).
    Hasher hasher(secret_);
    hasher.update("crux-file-1\n");
    const auto streamed = stream_file(hasher, file, size);
    if (!streamed || streamed->size != size || streamed->more) {
        return false;
    }
    // Digest guard: the content is the one the MAC'd manifest recorded (no mtime trust).
    return digest_equal(hasher.digest(), digest);
}
fs::path ObjectStore::put(const Digest& key, const fs::path& staged, const Digest& digest,
                          uint64_t size) const {
    if (get(key, digest, size)) {
        return staged;
    }
    std::error_code error;
    const auto destination = path(key);
    // Windows: replacing a file another process holds open (an on-access scanner reading a just
    // written entry, or a concurrent build linking from it) fails with ERROR_ACCESS_DENIED for as
    // long as the handle lives. Scanner handles are short-lived, so a few short retries replace a
    // damaged entry; a lasting holder still leaves the object in staging (best effort, no error).
    for (int attempt = 0;; ++attempt) {
        fs::rename(staged, destination, error);
        if (!error || attempt == 7) {
            break;
        }
#ifdef _WIN32
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
#else
        break;
#endif
    }
    return error ? staged : destination;
}
} // namespace crux
